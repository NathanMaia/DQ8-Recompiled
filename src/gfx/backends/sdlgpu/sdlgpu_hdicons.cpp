#include "gfx/backends/sdlgpu/sdlgpu_hdicons.h"

#include <SDL3/SDL.h>

#include <cstring>
#include <limits>
#include <utility>

namespace dq8::gfx {

namespace {

// Uploads width x height RGBA8 texels, `bytes` of them, into a new sampled texture,
// recorded into `commands`. Null with `error` set on failure. The same upload as the
// HD font's and the HD HUD's (sdlgpu_hdfont.cpp).
SDL_GPUTexture *uploadIconRgba(SDL_GPUDevice *device, SDL_GPUCommandBuffer *commands, uint32_t width,
                               uint32_t height, const uint8_t *rgba, uint32_t bytes, std::string &error) {
    SDL_GPUTextureCreateInfo info{};
    info.type = SDL_GPU_TEXTURETYPE_2D;
    info.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    info.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
    info.width = width;
    info.height = height;
    info.layer_count_or_depth = 1u;
    info.num_levels = 1u;
    SDL_GPUTexture *texture = SDL_CreateGPUTexture(device, &info);
    if (!texture) {
        error = std::string("SDL_CreateGPUTexture(hd icons): ") + SDL_GetError();
        return nullptr;
    }

    SDL_GPUTransferBufferCreateInfo tbInfo{};
    tbInfo.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
    tbInfo.size = bytes;
    SDL_GPUTransferBuffer *transfer = SDL_CreateGPUTransferBuffer(device, &tbInfo);
    if (!transfer) {
        error = std::string("SDL_CreateGPUTransferBuffer(hd icons): ") + SDL_GetError();
        SDL_ReleaseGPUTexture(device, texture);
        return nullptr;
    }
    void *mapped = SDL_MapGPUTransferBuffer(device, transfer, false);
    if (!mapped) {
        error = std::string("SDL_MapGPUTransferBuffer(hd icons): ") + SDL_GetError();
        SDL_ReleaseGPUTransferBuffer(device, transfer);
        SDL_ReleaseGPUTexture(device, texture);
        return nullptr;
    }
    std::memcpy(mapped, rgba, bytes);
    SDL_UnmapGPUTransferBuffer(device, transfer);

    SDL_GPUCopyPass *copy = SDL_BeginGPUCopyPass(commands);
    if (!copy) {
        error = std::string("SDL_BeginGPUCopyPass(hd icons): ") + SDL_GetError();
        SDL_ReleaseGPUTransferBuffer(device, transfer);
        SDL_ReleaseGPUTexture(device, texture);
        return nullptr;
    }
    SDL_GPUTextureTransferInfo from{};
    from.transfer_buffer = transfer;
    from.pixels_per_row = width;
    from.rows_per_layer = height;
    SDL_GPUTextureRegion to{};
    to.texture = texture;
    to.w = width;
    to.h = height;
    to.d = 1u;
    SDL_UploadToGPUTexture(copy, &from, &to, false);
    SDL_EndGPUCopyPass(copy);
    // SDL frees the buffer once the copy it records has run.
    SDL_ReleaseGPUTransferBuffer(device, transfer);
    return texture;
}

} // namespace

SdlGpuHdIcons::SdlGpuHdIcons(SdlGpuDevice &device) : m_device(device) {}

SdlGpuHdIcons::~SdlGpuHdIcons() { release(); }

bool SdlGpuHdIcons::built(GsButtonIcons style, uint32_t scale) const {
    for (const Set &set : m_sets)
        if (set.style == style && set.scale == scale)
            return true;
    return false;
}

const SdlGpuHdIcons::Cell *SdlGpuHdIcons::find(GsButtonIcons style, uint32_t scale, uint32_t x0,
                                               uint32_t y0, uint32_t x1, uint32_t y1) const {
    if (x0 >= x1 || y0 >= y1)
        return nullptr;
    for (const Set &set : m_sets) {
        if (set.style != style || set.scale != scale)
            continue;
        for (const Cell &cell : set.cells)
            if (x0 >= cell.x && x1 <= cell.x + cell.width && y0 >= cell.y && y1 <= cell.y + cell.height)
                return &cell;
        return nullptr;
    }
    return nullptr;
}

bool SdlGpuHdIcons::create(SDL_GPUCommandBuffer *commands, GsButtonIcons style, uint32_t scale,
                           std::string &error) {
    SDL_GPUDevice *device = m_device.handle();
    const std::vector<GsButtonIconHd> icons = gsButtonIconsHd(style, scale);
    if (!commands || !device || icons.empty()) {
        error = "hd icons: no device, command buffer or icons for this style and scale";
        return false;
    }
    Set set;
    set.style = style;
    set.scale = scale;
    for (const GsButtonIconHd &icon : icons) {
        const uint64_t bytes64 = uint64_t(icon.imageWidth) * uint64_t(icon.imageHeight) * 4ull;
        if (bytes64 > std::numeric_limits<uint32_t>::max() || icon.rgba.size() != bytes64) {
            error = "hd icons: an icon does not match its size";
            break;
        }
        SDL_GPUTexture *texture = uploadIconRgba(device, commands, icon.imageWidth, icon.imageHeight,
                                                 icon.rgba.data(), static_cast<uint32_t>(bytes64), error);
        if (!texture)
            break;
        set.cells.push_back({icon.x, icon.y, icon.width, icon.height, texture});
    }
    if (set.cells.size() != icons.size()) {
        for (const Cell &cell : set.cells)
            SDL_ReleaseGPUTexture(device, cell.texture);
        return false;
    }
    m_sets.push_back(std::move(set));
    return true;
}

void SdlGpuHdIcons::release() {
    SDL_GPUDevice *device = m_device.handle();
    if (device) {
        for (const Set &set : m_sets)
            for (const Cell &cell : set.cells)
                if (cell.texture)
                    SDL_ReleaseGPUTexture(device, cell.texture);
    }
    m_sets.clear();
    m_failed = false;
}

} // namespace dq8::gfx
