#include "gfx/backends/sdlgpu/sdlgpu_video.h"

#include <SDL3/SDL.h>

#include <cstdio>
#include <string>

#include "gs_reinterpret.vert.spv.h"
#include "gs_video.frag.spv.h"
#include "gs_video_restore.frag.spv.h"
#include "gs_video_upscale.frag.spv.h"
#ifdef DQ8_GFX_HAS_MSL
#include "gs_reinterpret.vert.msl.h"
#include "gs_video.frag.msl.h"
#include "gs_video_restore.frag.msl.h"
#include "gs_video_upscale.frag.msl.h"
#endif

namespace dq8::gfx {
namespace {

constexpr uint32_t kPassDeblock = 0u;
constexpr uint32_t kPassEasu = 1u;
constexpr uint32_t kPassRcas = 2u;
constexpr uint32_t kMaxOutputDim = 4096u;

SDL_GPUTexture *createTexture(SDL_GPUDevice *device, uint32_t width, uint32_t height,
                              SDL_GPUTextureFormat format) {
    SDL_GPUTextureCreateInfo info{};
    info.type = SDL_GPU_TEXTURETYPE_2D;
    info.format = format;
    info.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
    info.width = width;
    info.height = height;
    info.layer_count_or_depth = 1u;
    info.num_levels = 1u;
    return SDL_CreateGPUTexture(device, &info);
}

SDL_GPUGraphicsPipeline *createFullscreenPipeline(SDL_GPUDevice *device,
                                                  const uint32_t *fragSpirv, size_t fragSpirvSize,
#ifdef DQ8_GFX_HAS_MSL
                                                  const char *fragMsl, size_t fragMslSize,
#endif
                                                  uint32_t numSamplers,
                                                  SDL_GPUTextureFormat colorFormat,
                                                  const char *label, std::string &error) {
    SDL_GPUShaderCreateInfo vertexInfo{};
    vertexInfo.code = reinterpret_cast<const uint8_t *>(kGsReinterpretVertSpirv);
    vertexInfo.code_size = sizeof(kGsReinterpretVertSpirv);
    vertexInfo.entrypoint = "main";
    vertexInfo.format = SDL_GPU_SHADERFORMAT_SPIRV;
    vertexInfo.stage = SDL_GPU_SHADERSTAGE_VERTEX;

    SDL_GPUShaderCreateInfo fragmentInfo{};
    fragmentInfo.code = reinterpret_cast<const uint8_t *>(fragSpirv);
    fragmentInfo.code_size = fragSpirvSize;
    fragmentInfo.entrypoint = "main";
    fragmentInfo.format = SDL_GPU_SHADERFORMAT_SPIRV;
    fragmentInfo.stage = SDL_GPU_SHADERSTAGE_FRAGMENT;
    fragmentInfo.num_samplers = numSamplers;
    fragmentInfo.num_uniform_buffers = 1u;
#ifdef DQ8_GFX_HAS_MSL
    if ((SDL_GetGPUShaderFormats(device) & SDL_GPU_SHADERFORMAT_MSL) != 0) {
        vertexInfo.code = reinterpret_cast<const uint8_t *>(kGsReinterpretVertSpirvMsl);
        vertexInfo.code_size = sizeof(kGsReinterpretVertSpirvMsl);
        vertexInfo.entrypoint = "main0";
        vertexInfo.format = SDL_GPU_SHADERFORMAT_MSL;
        fragmentInfo.code = reinterpret_cast<const uint8_t *>(fragMsl);
        fragmentInfo.code_size = fragMslSize;
        fragmentInfo.entrypoint = "main0";
        fragmentInfo.format = SDL_GPU_SHADERFORMAT_MSL;
    }
#endif

    SDL_GPUShader *vertex = SDL_CreateGPUShader(device, &vertexInfo);
    if (!vertex) {
        error = std::string("SDL_CreateGPUShader(") + label + " vertex): " + SDL_GetError();
        return nullptr;
    }
    SDL_GPUShader *fragment = SDL_CreateGPUShader(device, &fragmentInfo);
    if (!fragment) {
        error = std::string("SDL_CreateGPUShader(") + label + " fragment): " + SDL_GetError();
        SDL_ReleaseGPUShader(device, vertex);
        return nullptr;
    }

    SDL_GPUColorTargetDescription colorTarget{};
    colorTarget.format = colorFormat;
    SDL_GPUGraphicsPipelineCreateInfo info{};
    info.vertex_shader = vertex;
    info.fragment_shader = fragment;
    info.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
    info.rasterizer_state.fill_mode = SDL_GPU_FILLMODE_FILL;
    info.rasterizer_state.cull_mode = SDL_GPU_CULLMODE_NONE;
    info.multisample_state.sample_count = SDL_GPU_SAMPLECOUNT_1;
    info.target_info.color_target_descriptions = &colorTarget;
    info.target_info.num_color_targets = 1u;

    SDL_GPUGraphicsPipeline *pipeline = SDL_CreateGPUGraphicsPipeline(device, &info);
    SDL_ReleaseGPUShader(device, fragment);
    SDL_ReleaseGPUShader(device, vertex);
    if (!pipeline)
        error = std::string("SDL_CreateGPUGraphicsPipeline(") + label + "): " + SDL_GetError();
    return pipeline;
}

void releaseTex(SDL_GPUDevice *device, SDL_GPUTexture *&tex) {
    if (device && tex)
        SDL_ReleaseGPUTexture(device, tex);
    tex = nullptr;
}

} // namespace

SdlGpuVideoEnhancer::SdlGpuVideoEnhancer(SdlGpuDevice &device) : m_device(device) {}

SdlGpuVideoEnhancer::~SdlGpuVideoEnhancer() { release(); }

bool SdlGpuVideoEnhancer::supportsFp16() const {
    if (!m_fp16Checked) {
        auto *self = const_cast<SdlGpuVideoEnhancer *>(this);
        self->m_fp16Checked = true;
        SDL_GPUDevice *device = m_device.handle();
        self->m_fp16Supported =
            device != nullptr &&
            SDL_GPUTextureSupportsFormat(device, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT,
                                         SDL_GPU_TEXTURETYPE_2D,
                                         SDL_GPU_TEXTUREUSAGE_COLOR_TARGET |
                                             SDL_GPU_TEXTUREUSAGE_SAMPLER);
    }
    return m_fp16Supported;
}

SdlGpuVideoQuality SdlGpuVideoEnhancer::effectiveQuality(SdlGpuVideoQuality requested) const {
    if (requested == SdlGpuVideoQuality::Off)
        return SdlGpuVideoQuality::Low;
    if (requested >= SdlGpuVideoQuality::Medium && (m_neuralFailed || !supportsFp16()))
        return SdlGpuVideoQuality::Low;
    return requested;
}

uint32_t SdlGpuVideoEnhancer::outputScaleFor(uint32_t texW, uint32_t texH,
                                             SdlGpuVideoQuality quality) const {
    const SdlGpuVideoQuality eff = effectiveQuality(quality);
    if (eff == SdlGpuVideoQuality::Ultra && 4u * texW <= kMaxOutputDim &&
        4u * texH <= kMaxOutputDim)
        return 4u;
    return 2u;
}

bool SdlGpuVideoEnhancer::wouldRecreate(uint32_t texW, uint32_t texH, uint32_t frameW,
                                        uint32_t frameH, SdlGpuVideoQuality quality) const {
    if (m_failed)
        return false;
    const SdlGpuVideoQuality eff = effectiveQuality(quality);
    const uint32_t outScale = outputScaleFor(texW, texH, eff);
    return !m_output || m_texW != texW || m_texH != texH || m_frameW != frameW ||
           m_frameH != frameH || m_allocQuality != eff || m_outScale != outScale;
}

bool SdlGpuVideoEnhancer::needsRender(SDL_GPUTexture *source, uint64_t generation, uint32_t texW,
                                      uint32_t texH, uint32_t frameW, uint32_t frameH,
                                      SdlGpuVideoQuality quality) const {
    if (m_failed)
        return false;
    const SdlGpuVideoQuality eff = effectiveQuality(quality);
    if (wouldRecreate(texW, texH, frameW, frameH, eff))
        return true;
    return !m_hasResult || source != m_lastSource || generation != m_lastGeneration ||
           eff != m_lastQuality;
}

void SdlGpuVideoEnhancer::releaseTextures() {
    SDL_GPUDevice *device = m_device.handle();
    releaseTex(device, m_deblock);
    releaseTex(device, m_upscale);
    for (int i = 0; i < 2; ++i) {
        releaseTex(device, m_featA[i]);
        releaseTex(device, m_featB[i]);
        releaseTex(device, m_feat2xA[i]);
        releaseTex(device, m_feat2xB[i]);
    }
    releaseTex(device, m_featLast2);
    releaseTex(device, m_restored);
    releaseTex(device, m_neural2x);
    releaseTex(device, m_feat2xLast2);
    releaseTex(device, m_neural4x);
    releaseTex(device, m_output);

    m_texW = m_texH = m_frameW = m_frameH = m_outScale = 0u;
    m_allocQuality = SdlGpuVideoQuality::Off;
    m_lastSource = nullptr;
    m_lastGeneration = 0u;
    m_lastQuality = SdlGpuVideoQuality::Off;
    m_hasResult = false;
}

void SdlGpuVideoEnhancer::release() {
    releaseTextures();
    SDL_GPUDevice *device = m_device.handle();
    if (device) {
        if (m_pipeline)
            SDL_ReleaseGPUGraphicsPipeline(device, m_pipeline);
        if (m_restorePipeline)
            SDL_ReleaseGPUGraphicsPipeline(device, m_restorePipeline);
        if (m_upscalePipeline)
            SDL_ReleaseGPUGraphicsPipeline(device, m_upscalePipeline);
    }
    m_pipeline = nullptr;
    m_restorePipeline = nullptr;
    m_upscalePipeline = nullptr;
    m_failed = false;
    m_neuralFailed = false;
    m_fp16Checked = false;
    m_fp16Supported = false;
}

bool SdlGpuVideoEnhancer::ensureClassicPipeline(std::string &error) {
    if (m_pipeline)
        return true;
    SDL_GPUDevice *device = m_device.handle();
    if (!device) {
        error = "video enhancer: no GPU device";
        return false;
    }
    m_pipeline = createFullscreenPipeline(device, kGsVideoFragSpirv, sizeof(kGsVideoFragSpirv),
#ifdef DQ8_GFX_HAS_MSL
                                          kGsVideoFragSpirvMsl, sizeof(kGsVideoFragSpirvMsl),
#endif
                                          1u, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM, "video", error);
    return m_pipeline != nullptr;
}

bool SdlGpuVideoEnhancer::ensureRestorePipeline(std::string &error) {
    if (m_restorePipeline)
        return true;
    SDL_GPUDevice *device = m_device.handle();
    if (!device) {
        error = "video enhancer: no GPU device";
        return false;
    }
    m_restorePipeline = createFullscreenPipeline(
        device, kGsVideoRestoreFragSpirv, sizeof(kGsVideoRestoreFragSpirv),
#ifdef DQ8_GFX_HAS_MSL
        kGsVideoRestoreFragSpirvMsl, sizeof(kGsVideoRestoreFragSpirvMsl),
#endif
        3u, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, "video restore", error);
    return m_restorePipeline != nullptr;
}

bool SdlGpuVideoEnhancer::ensureUpscalePipeline(std::string &error) {
    if (m_upscalePipeline)
        return true;
    SDL_GPUDevice *device = m_device.handle();
    if (!device) {
        error = "video enhancer: no GPU device";
        return false;
    }
    m_upscalePipeline = createFullscreenPipeline(
        device, kGsVideoUpscaleFragSpirv, sizeof(kGsVideoUpscaleFragSpirv),
#ifdef DQ8_GFX_HAS_MSL
        kGsVideoUpscaleFragSpirvMsl, sizeof(kGsVideoUpscaleFragSpirvMsl),
#endif
        4u, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, "video upscale", error);
    return m_upscalePipeline != nullptr;
}

bool SdlGpuVideoEnhancer::ensureTextures(uint32_t texW, uint32_t texH, uint32_t frameW,
                                         uint32_t frameH, SdlGpuVideoQuality quality,
                                         uint32_t outScale, std::string &error) {
    if (!wouldRecreate(texW, texH, frameW, frameH, quality))
        return true;
    SDL_GPUDevice *device = m_device.handle();
    releaseTextures();

    constexpr SDL_GPUTextureFormat kRgba8 = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    constexpr SDL_GPUTextureFormat kFp16 = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT;

    bool ok = true;
    m_output = createTexture(device, outScale * texW, outScale * texH, kRgba8);
    ok = ok && (m_output != nullptr);

    if (quality == SdlGpuVideoQuality::Low) {
        m_deblock = createTexture(device, frameW, frameH, kRgba8);
        m_upscale = createTexture(device, 2u * frameW, 2u * frameH, kRgba8);
        ok = ok && m_deblock && m_upscale;
    } else if (quality == SdlGpuVideoQuality::Medium) {
        for (int i = 0; i < 2; ++i) {
            m_featA[i] = createTexture(device, frameW, frameH, kFp16);
            m_featB[i] = createTexture(device, frameW, frameH, kFp16);
            ok = ok && m_featA[i] && m_featB[i];
        }
        m_restored = createTexture(device, frameW, frameH, kFp16);
        m_upscale = createTexture(device, 2u * frameW, 2u * frameH, kRgba8);
        ok = ok && m_restored && m_upscale;
    } else {
        // High or Ultra
        for (int i = 0; i < 2; ++i) {
            m_featA[i] = createTexture(device, frameW, frameH, kFp16);
            m_featB[i] = createTexture(device, frameW, frameH, kFp16);
            ok = ok && m_featA[i] && m_featB[i];
        }
        m_featLast2 = createTexture(device, frameW, frameH, kFp16);
        m_restored = createTexture(device, frameW, frameH, kFp16);
        m_neural2x = createTexture(device, 2u * frameW, 2u * frameH, kFp16);
        ok = ok && m_featLast2 && m_restored && m_neural2x;
        if (quality == SdlGpuVideoQuality::Ultra && outScale == 4u) {
            for (int i = 0; i < 2; ++i) {
                m_feat2xA[i] = createTexture(device, 2u * frameW, 2u * frameH, kFp16);
                m_feat2xB[i] = createTexture(device, 2u * frameW, 2u * frameH, kFp16);
                ok = ok && m_feat2xA[i] && m_feat2xB[i];
            }
            m_feat2xLast2 = createTexture(device, 2u * frameW, 2u * frameH, kFp16);
            m_neural4x = createTexture(device, 4u * frameW, 4u * frameH, kFp16);
            ok = ok && m_feat2xLast2 && m_neural4x;
        }
    }

    if (!ok) {
        error = std::string("SDL_CreateGPUTexture(video): ") + SDL_GetError();
        releaseTextures();
        return false;
    }

    m_texW = texW;
    m_texH = texH;
    m_frameW = frameW;
    m_frameH = frameH;
    m_outScale = outScale;
    m_allocQuality = quality;
    return true;
}

bool SdlGpuVideoEnhancer::recordClassicPass(SDL_GPUCommandBuffer *commands, SDL_GPUTexture *source,
                                            SDL_GPUTexture *target, uint32_t targetWidth,
                                            uint32_t targetHeight, uint32_t pass, uint32_t frameW,
                                            uint32_t frameH, uint32_t outScale,
                                            uint32_t sharpHundredths, std::string &error) {
    SDL_GPUColorTargetInfo colorTarget{};
    colorTarget.texture = target;
    colorTarget.load_op = SDL_GPU_LOADOP_DONT_CARE;
    colorTarget.store_op = SDL_GPU_STOREOP_STORE;
    SDL_GPURenderPass *renderPass = SDL_BeginGPURenderPass(commands, &colorTarget, 1u, nullptr);
    if (!renderPass) {
        error = std::string("SDL_BeginGPURenderPass(video): ") + SDL_GetError();
        return false;
    }
    SDL_BindGPUGraphicsPipeline(renderPass, m_pipeline);
    const SDL_GPUViewport viewport{0.0f, 0.0f, float(targetWidth), float(targetHeight), 0.0f, 1.0f};
    SDL_SetGPUViewport(renderPass, &viewport);
    const SDL_GPUTextureSamplerBinding binding{source, m_device.sampler()};
    SDL_BindGPUFragmentSamplers(renderPass, 0u, &binding, 1u);
    const uint32_t packed = (outScale & 0xFFu) | ((sharpHundredths & 0xFFu) << 8u);
    const uint32_t params[4] = {pass, frameW, frameH, packed};
    SDL_PushGPUFragmentUniformData(commands, 0u, params, sizeof(params));
    SDL_DrawGPUPrimitives(renderPass, 3u, 1u, 0u, 0u);
    SDL_EndGPURenderPass(renderPass);
    ++m_passesRecorded;
    return true;
}

bool SdlGpuVideoEnhancer::recordNeuralPass(SDL_GPUCommandBuffer *commands,
                                           SDL_GPUGraphicsPipeline *pipeline,
                                           const SDL_GPUTextureSamplerBinding *bindings,
                                           uint32_t bindingCount, SDL_GPUTexture *target,
                                           uint32_t targetWidth, uint32_t targetHeight,
                                           uint32_t pass, uint32_t inW, uint32_t inH,
                                           std::string &error) {
    SDL_GPUColorTargetInfo colorTarget{};
    colorTarget.texture = target;
    colorTarget.load_op = SDL_GPU_LOADOP_DONT_CARE;
    colorTarget.store_op = SDL_GPU_STOREOP_STORE;
    SDL_GPURenderPass *renderPass = SDL_BeginGPURenderPass(commands, &colorTarget, 1u, nullptr);
    if (!renderPass) {
        error = std::string("SDL_BeginGPURenderPass(video neural): ") + SDL_GetError();
        return false;
    }
    SDL_BindGPUGraphicsPipeline(renderPass, pipeline);
    const SDL_GPUViewport viewport{0.0f, 0.0f, float(targetWidth), float(targetHeight), 0.0f, 1.0f};
    SDL_SetGPUViewport(renderPass, &viewport);
    SDL_BindGPUFragmentSamplers(renderPass, 0u, bindings, bindingCount);
    const uint32_t params[4] = {pass, inW, inH, 0u};
    SDL_PushGPUFragmentUniformData(commands, 0u, params, sizeof(params));
    SDL_DrawGPUPrimitives(renderPass, 3u, 1u, 0u, 0u);
    SDL_EndGPURenderPass(renderPass);
    ++m_passesRecorded;
    return true;
}

bool SdlGpuVideoEnhancer::runRestoreCnn(SDL_GPUCommandBuffer *commands, SDL_GPUTexture *source,
                                        uint32_t frameW, uint32_t frameH, std::string &error) {
    SDL_GPUSampler *nearest = m_device.sampler();
    const SDL_GPUTextureSamplerBinding bSrc[3] = {{source, nearest}, {source, nearest}, {source, nearest}};
    const SDL_GPUTextureSamplerBinding bA[3] = {{m_featA[0], nearest}, {m_featA[1], nearest}, {source, nearest}};
    const SDL_GPUTextureSamplerBinding bB[3] = {{m_featB[0], nearest}, {m_featB[1], nearest}, {source, nearest}};
    const SDL_GPUTextureSamplerBinding bFinal[3] = {{source, nearest}, {m_featB[0], nearest}, {m_featB[1], nearest}};

    return recordNeuralPass(commands, m_restorePipeline, bSrc, 3u, m_featA[0], frameW, frameH, 0u, frameW, frameH, error) &&
           recordNeuralPass(commands, m_restorePipeline, bSrc, 3u, m_featA[1], frameW, frameH, 1u, frameW, frameH, error) &&
           recordNeuralPass(commands, m_restorePipeline, bA, 3u, m_featB[0], frameW, frameH, 2u, frameW, frameH, error) &&
           recordNeuralPass(commands, m_restorePipeline, bA, 3u, m_featB[1], frameW, frameH, 3u, frameW, frameH, error) &&
           recordNeuralPass(commands, m_restorePipeline, bB, 3u, m_featA[0], frameW, frameH, 4u, frameW, frameH, error) &&
           recordNeuralPass(commands, m_restorePipeline, bB, 3u, m_featA[1], frameW, frameH, 5u, frameW, frameH, error) &&
           recordNeuralPass(commands, m_restorePipeline, bA, 3u, m_featB[0], frameW, frameH, 6u, frameW, frameH, error) &&
           recordNeuralPass(commands, m_restorePipeline, bA, 3u, m_featB[1], frameW, frameH, 7u, frameW, frameH, error) &&
           recordNeuralPass(commands, m_restorePipeline, bFinal, 3u, m_restored, frameW, frameH, 8u, frameW, frameH, error);
}

bool SdlGpuVideoEnhancer::runUpscaleCnn2x(SDL_GPUCommandBuffer *commands, SDL_GPUTexture *input,
                                          SDL_GPUTexture *featA[2], SDL_GPUTexture *featB[2],
                                          SDL_GPUTexture *featLast2, SDL_GPUTexture *output,
                                          uint32_t inW, uint32_t inH, std::string &error) {
    SDL_GPUSampler *nearest = m_device.sampler();
    SDL_GPUSampler *linear = m_device.linearSampler();
    const SDL_GPUTextureSamplerBinding bIn[4] = {{input, nearest}, {input, nearest}, {input, nearest}, {input, nearest}};
    const SDL_GPUTextureSamplerBinding bA[4] = {{featA[0], nearest}, {featA[1], nearest}, {input, nearest}, {input, nearest}};
    const SDL_GPUTextureSamplerBinding bB[4] = {{featB[0], nearest}, {featB[1], nearest}, {input, nearest}, {input, nearest}};
    const SDL_GPUTextureSamplerBinding bD2S[4] = {{input, linear}, {featB[0], nearest}, {featB[1], nearest}, {featLast2, nearest}};

    return recordNeuralPass(commands, m_upscalePipeline, bIn, 4u, featA[0], inW, inH, 0u, inW, inH, error) &&
           recordNeuralPass(commands, m_upscalePipeline, bIn, 4u, featA[1], inW, inH, 1u, inW, inH, error) &&
           recordNeuralPass(commands, m_upscalePipeline, bA, 4u, featB[0], inW, inH, 2u, inW, inH, error) &&
           recordNeuralPass(commands, m_upscalePipeline, bA, 4u, featB[1], inW, inH, 3u, inW, inH, error) &&
           recordNeuralPass(commands, m_upscalePipeline, bB, 4u, featA[0], inW, inH, 4u, inW, inH, error) &&
           recordNeuralPass(commands, m_upscalePipeline, bB, 4u, featA[1], inW, inH, 5u, inW, inH, error) &&
           recordNeuralPass(commands, m_upscalePipeline, bA, 4u, featB[0], inW, inH, 6u, inW, inH, error) &&
           recordNeuralPass(commands, m_upscalePipeline, bA, 4u, featB[1], inW, inH, 7u, inW, inH, error) &&
           recordNeuralPass(commands, m_upscalePipeline, bA, 4u, featLast2, inW, inH, 8u, inW, inH, error) &&
           recordNeuralPass(commands, m_upscalePipeline, bD2S, 4u, output, 2u * inW, 2u * inH, 9u, inW, inH, error);
}

SDL_GPUTexture *SdlGpuVideoEnhancer::enhance(SDL_GPUCommandBuffer *commands, SDL_GPUTexture *source,
                                             uint32_t texW, uint32_t texH, uint32_t frameW,
                                             uint32_t frameH, uint64_t generation,
                                             SdlGpuVideoQuality quality, uint32_t &outScale,
                                             std::string &error) {
    outScale = 2u;
    if (!commands || !source) {
        error = "video enhancer: missing command buffer or source";
        return nullptr;
    }
    if (frameW == 0u || frameH == 0u || frameW > texW || frameH > texH) {
        error = "video enhancer: frame does not fit the source texture";
        return nullptr;
    }
    if (m_failed) {
        error = "video enhancer: disabled after an earlier creation failure";
        return nullptr;
    }

    if (!ensureClassicPipeline(error)) {
        m_failed = true;
        return nullptr;
    }

    SdlGpuVideoQuality eff = effectiveQuality(quality);
    if (eff >= SdlGpuVideoQuality::Medium && !ensureRestorePipeline(error)) {
        std::fprintf(stderr, "[gfx] neural restore unavailable, falling back to Low: %s\n", error.c_str());
        error.clear();
        m_neuralFailed = true;
        eff = SdlGpuVideoQuality::Low;
    }
    if (eff >= SdlGpuVideoQuality::High && !ensureUpscalePipeline(error)) {
        std::fprintf(stderr, "[gfx] neural upscale unavailable, falling back to Low: %s\n", error.c_str());
        error.clear();
        m_neuralFailed = true;
        eff = SdlGpuVideoQuality::Low;
    }

    outScale = outputScaleFor(texW, texH, eff);
    if (!ensureTextures(texW, texH, frameW, frameH, eff, outScale, error)) {
        m_failed = true;
        return nullptr;
    }
    if (m_hasResult && source == m_lastSource && generation == m_lastGeneration &&
        eff == m_lastQuality)
        return m_output;

    m_hasResult = false;
    bool ok = false;
    if (eff == SdlGpuVideoQuality::Low) {
        ok = recordClassicPass(commands, source, m_deblock, frameW, frameH, kPassDeblock, frameW,
                               frameH, 2u, 50u, error) &&
             recordClassicPass(commands, m_deblock, m_upscale, 2u * frameW, 2u * frameH,
                               kPassEasu, frameW, frameH, 2u, 50u, error) &&
             recordClassicPass(commands, m_upscale, m_output, 2u * texW, 2u * texH, kPassRcas,
                               frameW, frameH, 2u, 50u, error);
    } else if (eff == SdlGpuVideoQuality::Medium) {
        ok = runRestoreCnn(commands, source, frameW, frameH, error) &&
             recordClassicPass(commands, m_restored, m_upscale, 2u * frameW, 2u * frameH,
                               kPassEasu, frameW, frameH, 2u, 55u, error) &&
             recordClassicPass(commands, m_upscale, m_output, 2u * texW, 2u * texH, kPassRcas,
                               frameW, frameH, 2u, 55u, error);
    } else if (eff == SdlGpuVideoQuality::High) {
        ok = runRestoreCnn(commands, source, frameW, frameH, error) &&
             runUpscaleCnn2x(commands, m_restored, m_featA, m_featB, m_featLast2, m_neural2x,
                             frameW, frameH, error) &&
             recordClassicPass(commands, m_neural2x, m_output, 2u * texW, 2u * texH, kPassRcas,
                               frameW, frameH, 2u, 75u, error);
    } else {
        // Ultra (4x if within kMaxOutputDim, otherwise 2x)
        ok = runRestoreCnn(commands, source, frameW, frameH, error) &&
             runUpscaleCnn2x(commands, m_restored, m_featA, m_featB, m_featLast2, m_neural2x,
                             frameW, frameH, error);
        if (ok && outScale == 4u) {
            ok = runUpscaleCnn2x(commands, m_neural2x, m_feat2xA, m_feat2xB, m_feat2xLast2,
                                 m_neural4x, 2u * frameW, 2u * frameH, error) &&
                 recordClassicPass(commands, m_neural4x, m_output, 4u * texW, 4u * texH, kPassRcas,
                                   frameW, frameH, 4u, 85u, error);
        } else if (ok) {
            ok = recordClassicPass(commands, m_neural2x, m_output, 2u * texW, 2u * texH, kPassRcas,
                                   frameW, frameH, 2u, 75u, error);
        }
    }

    if (!ok)
        return nullptr;

    m_lastSource = source;
    m_lastGeneration = generation;
    m_lastQuality = eff;
    m_hasResult = true;
    return m_output;
}

} // namespace dq8::gfx
