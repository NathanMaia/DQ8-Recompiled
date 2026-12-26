// HD text font for the SDL GPU backend: the game's 4-bit text atlas, when it is
// a known one, is drawn from a texture that re-renders its glyphs at
// kHdFontScale times the texel density (gs_hd_font.h). Nothing is post-processed:
// the glyph art comes from a system font, uploaded once per atlas.
//
// Results are memoised by the texture cache serial a draw read the atlas at, so
// a draw that sees the same texels pays one lookup, a palette change or a new
// atlas pays a read, and a write outside the 506x208 region keeps the texture
// because its hash does not change.
//
// SdlGpuHdHud is the same for the menu's 256x256 8-bit HUD atlas (gs_hd_hud.h),
// with its own font, textures and memo.
#pragma once

#include "gfx/backends/sdlgpu/sdlgpu_device.h"
#include "gfx/gs/gs_hd_font.h"
#include "gfx/gs/gs_hd_hud.h"

#include <SDL3/SDL_gpu.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace dq8::gfx {

// The GS text atlas is 512x512 texels; the HD region is its top-left corner,
// kHdFontRegionW by kHdFontRegionH (gs_hd_font.h).
inline constexpr uint32_t kHdFontAtlasSide = 512u;

class SdlGpuHdFont {
public:
    // Textures kept at once. The atlas comes in a few palette variants, and a
    // full cache is emptied rather than evicted, which the caller flushes first.
    static constexpr std::size_t kMaxTextures = 4u;
    // Serials remembered, with or without a texture. Oldest dropped first.
    static constexpr std::size_t kMaxMemo = 32u;

    explicit SdlGpuHdFont(SdlGpuDevice &device);
    ~SdlGpuHdFont();

    SdlGpuHdFont(const SdlGpuHdFont &) = delete;
    SdlGpuHdFont &operator=(const SdlGpuHdFont &) = delete;

    // True when the region hash is one of kHdFontKnownHashes, or the test hook
    // accepts any atlas.
    bool recognised(uint64_t regionHash) const;

    // Tests only: any 4-bit atlas counts as the game's.
    void setAnyAtlasForTests(bool any) { m_anyAtlas = any; }
    // Tests only: the fonts to use instead of the system's. Empty is allowed.
    void setFontsForTests(std::vector<uint8_t> primary, std::vector<uint8_t> symbols);
    // The fonts, read from the system on first use unless set for tests.
    HdFontFaces faces();

    // The memo, keyed by texture cache serial. remembered() is true when the
    // serial was looked up before; `texture` is then the HD texture, or null
    // when that serial is not the font.
    bool remembered(uint64_t serial, SDL_GPUTexture *&texture) const;
    void remember(uint64_t serial, SDL_GPUTexture *texture);

    // The texture built for this region and palette, or null.
    SDL_GPUTexture *find(uint64_t regionHash, uint64_t paletteHash) const;
    bool full() const { return m_textures.size() >= kMaxTextures; }
    // Records the upload of `result` into `commands` and keeps the texture under
    // the two hashes. Null with `error` set on failure.
    SDL_GPUTexture *create(SDL_GPUCommandBuffer *commands, const HdFontResult &result,
                           uint64_t regionHash, uint64_t paletteHash, std::string &error);

    // Once a creation fails the font is off until release().
    bool failed() const { return m_failed; }
    void markFailed() { m_failed = true; }

    // Frees the textures and the memo. Callers must have flushed any queued
    // draw that samples them. Safe to call more than once.
    void release();

    static uint64_t paletteHash(const HdFontPalette &palette);

private:
    struct Texture {
        uint64_t regionHash = 0u;
        uint64_t paletteHash = 0u;
        SDL_GPUTexture *texture = nullptr;
    };
    struct Memo {
        uint64_t serial = 0u;
        SDL_GPUTexture *texture = nullptr;
    };

    SdlGpuDevice &m_device;
    std::vector<Texture> m_textures;
    std::vector<Memo> m_memo;
    std::vector<uint8_t> m_primary;
    std::vector<uint8_t> m_symbols;
    bool m_fontsLoaded = false;
    bool m_fontsForTests = false;
    bool m_anyAtlas = false;
    bool m_failed = false;
};

// HD HUD: the menu's 256x256 8-bit atlas, re-rendered in its declared digit and
// label cells at kHdHudScale times the texel density (gs_hd_hud.h). Two contents
// share the address, the menu digits and the 18px digits and words, so the cache
// holds a texture per set. A texture is keyed by its set and the hash of the
// set's cells (hdHudSetHash), so a content that comes back, at a new serial or
// after the other one, keeps its texture and is not built again.
class SdlGpuHdHud {
public:
    // Textures kept at once: each set in up to two contents. A full cache is
    // emptied rather than evicted, which the caller flushes first.
    static constexpr std::size_t kMaxTextures = 4u;
    // Serials remembered, with or without a texture. Oldest dropped first.
    static constexpr std::size_t kMaxMemo = 32u;

    // What a serial's atlas is. `texture` is null when the atlas is not replaced.
    struct Entry {
        HdHudSet set = HdHudSet::Menu;
        SDL_GPUTexture *texture = nullptr;
    };

    explicit SdlGpuHdHud(SdlGpuDevice &device);
    ~SdlGpuHdHud();

    SdlGpuHdHud(const SdlGpuHdHud &) = delete;
    SdlGpuHdHud &operator=(const SdlGpuHdHud &) = delete;

    // The set the atlas is, by its known hashes (or the test hook), and the hash
    // of that set's cells. False when the atlas is not a HUD content.
    bool recognise(const HdHudSource &atlas, HdHudSet &set, uint64_t &cellHash) const;

    // The memo, keyed by texture cache serial. remembered() is true when the
    // serial was looked up before; `entry` is then what it was read as.
    bool remembered(uint64_t serial, Entry &entry) const;
    void remember(uint64_t serial, const Entry &entry);

    // The texture built for this set and cell hash, or null.
    SDL_GPUTexture *find(HdHudSet set, uint64_t cellHash) const;
    bool full() const { return m_textures.size() >= kMaxTextures; }
    // Records the upload of `result` into `commands` and keeps the texture under
    // the set and hash. Null with `error` set on failure.
    SDL_GPUTexture *create(SDL_GPUCommandBuffer *commands, const HdHudResult &result,
                           HdHudSet set, uint64_t cellHash, std::string &error);

    // Once a creation fails the HUD is off until release().
    bool failed() const { return m_failed; }
    void markFailed() { m_failed = true; }

    // The font bytes for `set`. Menu and Text18 read hdHudLoadFont on first use; Titles
    // uses the HD text font's primary face (hdFontLoadFiles, so DQ8_HD_FONT_FILE applies).
    // Empty when no usable font exists; the module then draws nothing.
    std::span<const uint8_t> font(HdHudSet set);
    // Tests only: the font to use instead of the system's, for every set. Empty is allowed.
    void setFontForTests(std::vector<uint8_t> bytes);
    // Tests only: every atlas is recognised as `set`, whatever its hash.
    void setAnyAtlasForTests(bool any, HdHudSet set = HdHudSet::Menu);

    // Frees the textures and the memo. Callers must have flushed any queued draw
    // that samples them. Safe to call more than once. The font is kept.
    void release();

private:
    struct Texture {
        HdHudSet set = HdHudSet::Menu;
        uint64_t cellHash = 0u;
        SDL_GPUTexture *texture = nullptr;
    };
    struct Memo {
        uint64_t serial = 0u;
        Entry entry;
    };

    SdlGpuDevice &m_device;
    std::vector<Texture> m_textures;
    std::vector<Memo> m_memo;
    std::vector<uint8_t> m_font;
    bool m_fontLoaded = false;
    bool m_fontForTests = false;
    std::vector<uint8_t> m_titlesFont;
    bool m_titlesFontLoaded = false;
    bool m_anyAtlas = false;
    HdHudSet m_anySet = HdHudSet::Menu;
    bool m_failed = false;
};

} // namespace dq8::gfx
