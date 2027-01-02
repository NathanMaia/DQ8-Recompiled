#include "gfx/backends/sdlgpu/sdlgpu_crt.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cmath>
#include <string>

#include "gs_crt_blur.frag.spv.h"
#include "gs_crt_consumer.frag.spv.h"
#include "gs_crt_hyllian.frag.spv.h"
#include "gs_crt_mattias.frag.spv.h"
#include "gs_crt_newpixie.frag.spv.h"
#include "gs_crt_scanlines.frag.spv.h"
#include "gs_reinterpret.vert.spv.h"
#ifdef DQ8_GFX_HAS_MSL
#include "gs_crt_blur.frag.msl.h"
#include "gs_crt_consumer.frag.msl.h"
#include "gs_crt_hyllian.frag.msl.h"
#include "gs_crt_mattias.frag.msl.h"
#include "gs_crt_newpixie.frag.msl.h"
#include "gs_crt_scanlines.frag.msl.h"
#include "gs_reinterpret.vert.msl.h"
#endif

namespace dq8::gfx {
namespace {

// The animation clock wraps at 192*pi seconds. A term sin(w*t) is continuous across the wrap
// when 96*w is a whole number, as the scanline band's 3.5 rad/s (336/96) is. Every other
// animated frequency must follow the same rule.
constexpr double kAnimationPeriod = 603.1857894892403;

// A shader as the pipeline takes it: SPIR-V, or MSL on Metal.
struct ShaderCode {
    const uint8_t *data = nullptr;
    std::size_t size = 0u;
    SDL_GPUShaderFormat format = SDL_GPU_SHADERFORMAT_SPIRV;
    const char *entrypoint = "main";
};

// Wraps an embedded array: SPIR-V words, or MSL text with its NUL.
template <typename T, std::size_t N>
ShaderCode makeCode(const T (&code)[N], SDL_GPUShaderFormat format, const char *entrypoint) {
    return {reinterpret_cast<const uint8_t *>(code), sizeof(code), format, entrypoint};
}

// Whether the device takes the Metal copies of the shaders.
bool usesMsl([[maybe_unused]] SDL_GPUDevice *device) {
#ifdef DQ8_GFX_HAS_MSL
    return (SDL_GetGPUShaderFormats(device) & SDL_GPU_SHADERFORMAT_MSL) != 0;
#else
    return false;
#endif
}

ShaderCode vertexCode([[maybe_unused]] bool msl) {
#ifdef DQ8_GFX_HAS_MSL
    if (msl)
        return makeCode(kGsReinterpretVertSpirvMsl, SDL_GPU_SHADERFORMAT_MSL, "main0");
#endif
    return makeCode(kGsReinterpretVertSpirv, SDL_GPU_SHADERFORMAT_SPIRV, "main");
}

// The fragment shader of a filter. Off has none.
ShaderCode filterCode(SdlGpuCrtFilter filter, [[maybe_unused]] bool msl) {
#ifdef DQ8_GFX_HAS_MSL
    if (msl) {
        switch (filter) {
        case SdlGpuCrtFilter::Scanlines:
            return makeCode(kGsCrtScanlinesFragSpirvMsl, SDL_GPU_SHADERFORMAT_MSL, "main0");
        case SdlGpuCrtFilter::Mattias:
            return makeCode(kGsCrtMattiasFragSpirvMsl, SDL_GPU_SHADERFORMAT_MSL, "main0");
        case SdlGpuCrtFilter::Hyllian:
            return makeCode(kGsCrtHyllianFragSpirvMsl, SDL_GPU_SHADERFORMAT_MSL, "main0");
        case SdlGpuCrtFilter::NewPixie:
            return makeCode(kGsCrtNewPixieFragSpirvMsl, SDL_GPU_SHADERFORMAT_MSL, "main0");
        case SdlGpuCrtFilter::Consumer:
            return makeCode(kGsCrtConsumerFragSpirvMsl, SDL_GPU_SHADERFORMAT_MSL, "main0");
        case SdlGpuCrtFilter::Off:
            break;
        }
        return {};
    }
#endif
    switch (filter) {
    case SdlGpuCrtFilter::Scanlines:
        return makeCode(kGsCrtScanlinesFragSpirv, SDL_GPU_SHADERFORMAT_SPIRV, "main");
    case SdlGpuCrtFilter::Mattias:
        return makeCode(kGsCrtMattiasFragSpirv, SDL_GPU_SHADERFORMAT_SPIRV, "main");
    case SdlGpuCrtFilter::Hyllian:
        return makeCode(kGsCrtHyllianFragSpirv, SDL_GPU_SHADERFORMAT_SPIRV, "main");
    case SdlGpuCrtFilter::NewPixie:
        return makeCode(kGsCrtNewPixieFragSpirv, SDL_GPU_SHADERFORMAT_SPIRV, "main");
    case SdlGpuCrtFilter::Consumer:
        return makeCode(kGsCrtConsumerFragSpirv, SDL_GPU_SHADERFORMAT_SPIRV, "main");
    case SdlGpuCrtFilter::Off:
        break;
    }
    return {};
}

ShaderCode blurCode([[maybe_unused]] bool msl) {
#ifdef DQ8_GFX_HAS_MSL
    if (msl)
        return makeCode(kGsCrtBlurFragSpirvMsl, SDL_GPU_SHADERFORMAT_MSL, "main0");
#endif
    return makeCode(kGsCrtBlurFragSpirv, SDL_GPU_SHADERFORMAT_SPIRV, "main");
}

// A pipeline that draws one triangle over the target with `fragment`. The
// fragment stage reads two samplers at set 2 and one uniform block at set 3.
SDL_GPUGraphicsPipeline *buildPipeline(SDL_GPUDevice *device, const ShaderCode &vertex,
                                       const ShaderCode &fragment, std::string &error) {
    SDL_GPUShaderCreateInfo vertexInfo{};
    vertexInfo.code = vertex.data;
    vertexInfo.code_size = vertex.size;
    vertexInfo.entrypoint = vertex.entrypoint;
    vertexInfo.format = vertex.format;
    vertexInfo.stage = SDL_GPU_SHADERSTAGE_VERTEX;
    SDL_GPUShaderCreateInfo fragmentInfo{};
    fragmentInfo.code = fragment.data;
    fragmentInfo.code_size = fragment.size;
    fragmentInfo.entrypoint = fragment.entrypoint;
    fragmentInfo.format = fragment.format;
    fragmentInfo.stage = SDL_GPU_SHADERSTAGE_FRAGMENT;
    fragmentInfo.num_samplers = 2u;
    fragmentInfo.num_uniform_buffers = 1u;
    SDL_GPUShader *vertexShader = SDL_CreateGPUShader(device, &vertexInfo);
    if (!vertexShader) {
        error = std::string("SDL_CreateGPUShader(crt vertex): ") + SDL_GetError();
        return nullptr;
    }
    SDL_GPUShader *fragmentShader = SDL_CreateGPUShader(device, &fragmentInfo);
    if (!fragmentShader) {
        error = std::string("SDL_CreateGPUShader(crt fragment): ") + SDL_GetError();
        SDL_ReleaseGPUShader(device, vertexShader);
        return nullptr;
    }
    SDL_GPUColorTargetDescription colorTarget{};
    colorTarget.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    SDL_GPUGraphicsPipelineCreateInfo info{};
    info.vertex_shader = vertexShader;
    info.fragment_shader = fragmentShader;
    info.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
    info.rasterizer_state.fill_mode = SDL_GPU_FILLMODE_FILL;
    info.rasterizer_state.cull_mode = SDL_GPU_CULLMODE_NONE;
    info.multisample_state.sample_count = SDL_GPU_SAMPLECOUNT_1;
    info.target_info.color_target_descriptions = &colorTarget;
    info.target_info.num_color_targets = 1u;
    SDL_GPUGraphicsPipeline *pipeline = SDL_CreateGPUGraphicsPipeline(device, &info);
    if (!pipeline)
        error = std::string("SDL_CreateGPUGraphicsPipeline(crt): ") + SDL_GetError();
    SDL_ReleaseGPUShader(device, fragmentShader);
    SDL_ReleaseGPUShader(device, vertexShader);
    return pipeline;
}

// An RGBA8 texture that a pass draws into and a later pass samples.
SDL_GPUTexture *createCopy(SDL_GPUDevice *device, uint32_t width, uint32_t height) {
    SDL_GPUTextureCreateInfo info{};
    info.type = SDL_GPU_TEXTURETYPE_2D;
    info.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    info.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
    info.width = width;
    info.height = height;
    info.layer_count_or_depth = 1u;
    info.num_levels = 1u;
    return SDL_CreateGPUTexture(device, &info);
}

// The tube-size copy: `lines` rows, and the picture's columns at that line
// count. A picture with fewer rows keeps its own size.
void copySize(int lines, uint32_t width, uint32_t height, uint32_t &copyWidth, uint32_t &copyHeight) {
    const uint32_t lineCount = static_cast<uint32_t>(std::max(lines, 1));
    copyHeight = std::min(lineCount, height);
    copyWidth = std::max<uint32_t>(1u, static_cast<uint32_t>(std::lround(double(copyHeight) * width / height)));
}

} // namespace

SdlGpuCrt::SdlGpuCrt(SdlGpuDevice &device) : m_device(device) {}

SdlGpuCrt::~SdlGpuCrt() { release(); }

GsCrtUniforms SdlGpuCrt::uniforms(const SdlGpuCrtOptions &options, uint32_t width, uint32_t height,
                                  double seconds) {
    const double w = std::max<uint32_t>(width, 1u);
    const double h = std::max<uint32_t>(height, 1u);
    const double lines = std::max(options.lines, 1);
    GsCrtUniforms params{};
    params.size[0] = float(w);
    params.size[1] = float(h);
    params.size[2] = float(1.0 / w);
    params.size[3] = float(1.0 / h);
    params.tube[0] = float(lines);
    params.tube[1] = float(lines * w / h);
    params.tube[2] = float(h / 1080.0);
    params.tube[3] = float(std::max(1.0, std::floor(h / 1080.0 + 0.5)));
    params.look[0] = float(options.scanlines / 100.0);
    params.look[1] = float(options.brightness / 100.0);
    params.look[2] = float(options.curvature / 50.0);
    if (options.animation) {
        params.look[3] = float(std::fmod(seconds, kAnimationPeriod));
        params.extra[0] = 1.0f;
    }
    return params;
}

bool SdlGpuCrt::render(SDL_GPUCommandBuffer *commands, SDL_GPUTexture *picture, SDL_GPUTexture *destination,
                       uint32_t width, uint32_t height, const SdlGpuCrtOptions &options, double seconds,
                       std::string &error) {
    if (!commands || !picture || !destination || !m_device.handle() || width == 0u || height == 0u ||
        options.filter == SdlGpuCrtFilter::Off) {
        error = "crt: missing device, command buffer, texture, size or filter";
        return false;
    }
    if (m_failed) {
        error = "crt: disabled after an earlier failure";
        return false;
    }
    if (m_failureForTests) {
        m_failed = true;
        error = "crt: failure forced by a test";
        return false;
    }
    if (!recordChain(commands, picture, destination, width, height, options, seconds, error)) {
        m_failed = true;
        return false;
    }
    return true;
}

bool SdlGpuCrt::recordChain(SDL_GPUCommandBuffer *commands, SDL_GPUTexture *picture, SDL_GPUTexture *destination,
                            uint32_t width, uint32_t height, const SdlGpuCrtOptions &options, double seconds,
                            std::string &error) {
    const SdlGpuCrtFilter filter = options.filter;
    const bool usesCopy = filter == SdlGpuCrtFilter::Consumer || filter == SdlGpuCrtFilter::NewPixie;
    const GsCrtUniforms params = uniforms(options, width, height, seconds);
    if (!ensurePipeline(filter, error))
        return false;

    // The filters that read only the picture repeat it in the second slot.
    SDL_GPUTexture *second = picture;
    if (usesCopy) {
        uint32_t copyWidth = 0u;
        uint32_t copyHeight = 0u;
        copySize(options.lines, width, height, copyWidth, copyHeight);
        if (!ensureCopies(copyWidth, copyHeight, error))
            return false;
        if (!m_device.resampleArea(commands, picture, width, height, m_soft, copyWidth, copyHeight, error))
            return false;
        second = m_soft;
        if (filter == SdlGpuCrtFilter::NewPixie) {
            // NewPixie's ghosts read the blur of the copy.
            if (!ensureBlurPipeline(error))
                return false;
            if (!recordPass(commands, m_blurPipeline, m_soft, m_soft, m_softBlur, copyWidth, copyHeight,
                            params, error))
                return false;
            second = m_softBlur;
        }
    }
    return recordPass(commands, m_pipelines[static_cast<std::size_t>(filter)], picture, second, destination,
                      width, height, params, error);
}

bool SdlGpuCrt::recordPass(SDL_GPUCommandBuffer *commands, SDL_GPUGraphicsPipeline *pipeline,
                           SDL_GPUTexture *first, SDL_GPUTexture *second, SDL_GPUTexture *target,
                           uint32_t targetWidth, uint32_t targetHeight, const GsCrtUniforms &params,
                           std::string &error) {
    SDL_GPUColorTargetInfo colorTarget{};
    colorTarget.texture = target;
    colorTarget.load_op = SDL_GPU_LOADOP_DONT_CARE;
    colorTarget.store_op = SDL_GPU_STOREOP_STORE;
    SDL_GPURenderPass *pass = SDL_BeginGPURenderPass(commands, &colorTarget, 1u, nullptr);
    if (!pass) {
        error = std::string("SDL_BeginGPURenderPass(crt): ") + SDL_GetError();
        return false;
    }
    SDL_BindGPUGraphicsPipeline(pass, pipeline);
    const SDL_GPUViewport viewport{0.0f, 0.0f, float(targetWidth), float(targetHeight), 0.0f, 1.0f};
    SDL_SetGPUViewport(pass, &viewport);
    const SDL_GPUTextureSamplerBinding bindings[2] = {{first, m_device.linearSampler()},
                                                      {second, m_device.linearSampler()}};
    SDL_BindGPUFragmentSamplers(pass, 0u, bindings, 2u);
    SDL_PushGPUFragmentUniformData(commands, 0u, &params, sizeof(params));
    SDL_DrawGPUPrimitives(pass, 3u, 1u, 0u, 0u);
    SDL_EndGPURenderPass(pass);
    return true;
}

bool SdlGpuCrt::ensurePipeline(SdlGpuCrtFilter filter, std::string &error) {
    SDL_GPUGraphicsPipeline *&pipeline = m_pipelines[static_cast<std::size_t>(filter)];
    if (pipeline)
        return true;
    SDL_GPUDevice *device = m_device.handle();
    const bool msl = usesMsl(device);
    pipeline = buildPipeline(device, vertexCode(msl), filterCode(filter, msl), error);
    return pipeline != nullptr;
}

bool SdlGpuCrt::ensureBlurPipeline(std::string &error) {
    if (m_blurPipeline)
        return true;
    SDL_GPUDevice *device = m_device.handle();
    const bool msl = usesMsl(device);
    m_blurPipeline = buildPipeline(device, vertexCode(msl), blurCode(msl), error);
    return m_blurPipeline != nullptr;
}

bool SdlGpuCrt::ensureCopies(uint32_t width, uint32_t height, std::string &error) {
    if (m_soft && m_softWidth == width && m_softHeight == height)
        return true;
    releaseCopies();
    SDL_GPUDevice *device = m_device.handle();
    m_soft = createCopy(device, width, height);
    m_softBlur = createCopy(device, width, height);
    if (!m_soft || !m_softBlur) {
        error = std::string("SDL_CreateGPUTexture(crt): ") + SDL_GetError();
        releaseCopies();
        return false;
    }
    m_softWidth = width;
    m_softHeight = height;
    return true;
}

void SdlGpuCrt::releaseCopies() {
    SDL_GPUDevice *device = m_device.handle();
    if (device) {
        if (m_soft)
            SDL_ReleaseGPUTexture(device, m_soft);
        if (m_softBlur)
            SDL_ReleaseGPUTexture(device, m_softBlur);
    }
    m_soft = nullptr;
    m_softBlur = nullptr;
    m_softWidth = 0u;
    m_softHeight = 0u;
}

void SdlGpuCrt::release() {
    releaseCopies();
    SDL_GPUDevice *device = m_device.handle();
    if (device) {
        for (SDL_GPUGraphicsPipeline *pipeline : m_pipelines)
            if (pipeline)
                SDL_ReleaseGPUGraphicsPipeline(device, pipeline);
        if (m_blurPipeline)
            SDL_ReleaseGPUGraphicsPipeline(device, m_blurPipeline);
    }
    m_pipelines.fill(nullptr);
    m_blurPipeline = nullptr;
    m_failed = false;
}

bool SdlGpuCrt::resourcesHeldForTests() const {
    if (m_blurPipeline || m_soft || m_softBlur)
        return true;
    for (const SDL_GPUGraphicsPipeline *pipeline : m_pipelines)
        if (pipeline)
            return true;
    return false;
}

} // namespace dq8::gfx
