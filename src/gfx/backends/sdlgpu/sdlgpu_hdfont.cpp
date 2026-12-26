#include "gfx/backends/sdlgpu/sdlgpu_hdfont.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cstring>
#include <iterator>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <utility>

namespace dq8::gfx {

namespace {

// FNV-1a over the palette entries, the same byte order hdFontRegionHash uses.
uint64_t hashEntry(uint64_t hash, uint8_t value) {
    return (hash ^ value) * 1099511628211ull;
}

// Uploads width x height RGBA8 texels, `bytes` of them, into a new sampled texture,
// recorded into `commands`. `what` names the caller in error messages. Null with
// `error` set on failure.
SDL_GPUTexture *uploadRgba(SDL_GPUDevice *device, SDL_GPUCommandBuffer *commands, uint32_t width,
                           uint32_t height, const uint8_t *rgba, uint32_t bytes, const char *what,
                           std::string &error) {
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
        error = std::string("SDL_CreateGPUTexture(") + what + "): " + SDL_GetError();
        return nullptr;
    }

    SDL_GPUTransferBufferCreateInfo tbInfo{};
    tbInfo.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
    tbInfo.size = bytes;
    SDL_GPUTransferBuffer *transfer = SDL_CreateGPUTransferBuffer(device, &tbInfo);
    if (!transfer) {
        error = std::string("SDL_CreateGPUTransferBuffer(") + what + "): " + SDL_GetError();
        SDL_ReleaseGPUTexture(device, texture);
        return nullptr;
    }
    void *mapped = SDL_MapGPUTransferBuffer(device, transfer, false);
    if (!mapped) {
        error = std::string("SDL_MapGPUTransferBuffer(") + what + "): " + SDL_GetError();
        SDL_ReleaseGPUTransferBuffer(device, transfer);
        SDL_ReleaseGPUTexture(device, texture);
        return nullptr;
    }
    std::memcpy(mapped, rgba, bytes);
    SDL_UnmapGPUTransferBuffer(device, transfer);

    SDL_GPUCopyPass *copy = SDL_BeginGPUCopyPass(commands);
    if (!copy) {
        error = std::string("SDL_BeginGPUCopyPass(") + what + "): " + SDL_GetError();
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

SdlGpuHdFont::SdlGpuHdFont(SdlGpuDevice &device) : m_device(device) {}

SdlGpuHdFont::~SdlGpuHdFont() { release(); }

uint64_t SdlGpuHdFont::paletteHash(const HdFontPalette &palette) {
    uint64_t hash = 1469598103934665603ull;
    for (const HdFontPaletteEntry &e : palette) {
        hash = hashEntry(hash, e.r);
        hash = hashEntry(hash, e.g);
        hash = hashEntry(hash, e.b);
        hash = hashEntry(hash, e.a);
    }
    return hash;
}

bool SdlGpuHdFont::recognised(uint64_t regionHash) const {
    if (m_anyAtlas)
        return true;
    return std::find(std::begin(kHdFontKnownHashes), std::end(kHdFontKnownHashes), regionHash) !=
           std::end(kHdFontKnownHashes);
}

void SdlGpuHdFont::setFontsForTests(std::vector<uint8_t> primary, std::vector<uint8_t> symbols) {
    m_primary = std::move(primary);
    m_symbols = std::move(symbols);
    m_fontsForTests = true;
    m_fontsLoaded = true;
}

HdFontFaces SdlGpuHdFont::faces() {
    if (!m_fontsLoaded) {
        m_fontsLoaded = true;
        if (!m_fontsForTests) {
            HdFontFileSet files = hdFontLoadFiles();
            m_primary = std::move(files.primary);
            m_symbols = std::move(files.symbols);
        }
    }
    HdFontFaces out;
    out.primary = m_primary;
    out.symbols = m_symbols;
    return out;
}

bool SdlGpuHdFont::remembered(uint64_t serial, SDL_GPUTexture *&texture) const {
    for (const Memo &memo : m_memo) {
        if (memo.serial == serial) {
            texture = memo.texture;
            return true;
        }
    }
    return false;
}

void SdlGpuHdFont::remember(uint64_t serial, SDL_GPUTexture *texture) {
    for (Memo &memo : m_memo) {
        if (memo.serial == serial) {
            memo.texture = texture;
            return;
        }
    }
    if (m_memo.size() >= kMaxMemo)
        m_memo.erase(m_memo.begin());
    m_memo.push_back({serial, texture});
}

SDL_GPUTexture *SdlGpuHdFont::find(uint64_t regionHash, uint64_t paletteHash) const {
    for (const Texture &t : m_textures)
        if (t.regionHash == regionHash && t.paletteHash == paletteHash)
            return t.texture;
    return nullptr;
}

SDL_GPUTexture *SdlGpuHdFont::create(SDL_GPUCommandBuffer *commands, const HdFontResult &result,
                                     uint64_t regionHash, uint64_t paletteHash, std::string &error) {
    SDL_GPUDevice *device = m_device.handle();
    if (!commands || !device || result.status != HdFontStatus::Ok || result.width == 0u ||
        result.height == 0u) {
        error = "hd font: no device, command buffer or result";
        return nullptr;
    }
    const uint64_t bytes64 = uint64_t(result.width) * uint64_t(result.height) * 4ull;
    if (bytes64 > std::numeric_limits<uint32_t>::max() || result.rgba.size() != bytes64) {
        error = "hd font: result does not match its size";
        return nullptr;
    }
    const uint32_t bytes = static_cast<uint32_t>(bytes64);
    SDL_GPUTexture *texture = uploadRgba(device, commands, result.width, result.height,
                                         result.rgba.data(), bytes, "hd font", error);
    if (!texture)
        return nullptr;
    m_textures.push_back({regionHash, paletteHash, texture});
    return texture;
}

void SdlGpuHdFont::release() {
    SDL_GPUDevice *device = m_device.handle();
    if (device) {
        for (const Texture &t : m_textures)
            if (t.texture)
                SDL_ReleaseGPUTexture(device, t.texture);
    }
    m_textures.clear();
    m_memo.clear();
    m_failed = false;
}

SdlGpuHdHud::SdlGpuHdHud(SdlGpuDevice &device) : m_device(device) {}

SdlGpuHdHud::~SdlGpuHdHud() { release(); }

bool SdlGpuHdHud::recognise(const HdHudSource &atlas, HdHudSet &set, uint64_t &cellHash) const {
    if (m_anyAtlas) {
        set = m_anySet;
    } else {
        const std::optional<HdHudSet> known = hdHudRecognise(atlas);
        if (!known)
            return false;
        set = *known;
    }
    cellHash = hdHudSetHash(set, atlas);
    return cellHash != 0u;
}

bool SdlGpuHdHud::remembered(uint64_t serial, Entry &entry) const {
    for (const Memo &memo : m_memo) {
        if (memo.serial == serial) {
            entry = memo.entry;
            return true;
        }
    }
    return false;
}

void SdlGpuHdHud::remember(uint64_t serial, const Entry &entry) {
    for (Memo &memo : m_memo) {
        if (memo.serial == serial) {
            memo.entry = entry;
            return;
        }
    }
    if (m_memo.size() >= kMaxMemo)
        m_memo.erase(m_memo.begin());
    m_memo.push_back({serial, entry});
}

SDL_GPUTexture *SdlGpuHdHud::find(HdHudSet set, uint64_t cellHash) const {
    for (const Texture &t : m_textures)
        if (t.set == set && t.cellHash == cellHash)
            return t.texture;
    return nullptr;
}

SDL_GPUTexture *SdlGpuHdHud::create(SDL_GPUCommandBuffer *commands, const HdHudResult &result,
                                    HdHudSet set, uint64_t cellHash, std::string &error) {
    SDL_GPUDevice *device = m_device.handle();
    if (!commands || !device || result.status != HdHudStatus::Ok || result.width == 0u ||
        result.height == 0u) {
        error = "hd hud: no device, command buffer or result";
        return nullptr;
    }
    const uint64_t bytes64 = uint64_t(result.width) * uint64_t(result.height) * 4ull;
    if (bytes64 > std::numeric_limits<uint32_t>::max() || result.rgba.size() != bytes64) {
        error = "hd hud: result does not match its size";
        return nullptr;
    }
    SDL_GPUTexture *texture =
        uploadRgba(device, commands, result.width, result.height, result.rgba.data(),
                   static_cast<uint32_t>(bytes64), "hd hud", error);
    if (!texture)
        return nullptr;
    m_textures.push_back({set, cellHash, texture});
    return texture;
}

std::span<const uint8_t> SdlGpuHdHud::font(HdHudSet set) {
    if (set == HdHudSet::Titles) {
        // The Titles letters are the HD text font's face, as the HD text draws them.
        if (!m_titlesFontLoaded) {
            m_titlesFontLoaded = true;
            m_titlesFont = hdFontLoadFiles().primary;
        }
        return m_titlesFont;
    }
    if (!m_fontLoaded) {
        m_fontLoaded = true;
        HdHudFontFile file = hdHudLoadFont();
        m_font = std::move(file.bytes);
    }
    return m_font;
}

void SdlGpuHdHud::setFontForTests(std::vector<uint8_t> bytes) {
    m_font = bytes;
    m_fontLoaded = true;
    m_titlesFont = std::move(bytes);
    m_titlesFontLoaded = true;
}

void SdlGpuHdHud::setAnyAtlasForTests(bool any, HdHudSet set) {
    m_anyAtlas = any;
    m_anySet = set;
}

void SdlGpuHdHud::release() {
    SDL_GPUDevice *device = m_device.handle();
    if (device) {
        for (const Texture &t : m_textures)
            if (t.texture)
                SDL_ReleaseGPUTexture(device, t.texture);
    }
    m_textures.clear();
    m_memo.clear();
    m_failed = false;
}

} // namespace dq8::gfx
