// HD texture pack, core. Decides which GS texture regions have replacement art
// and where that art lives. Pure CPU: no graphics API and no SDL, so the texture
// cache can call it without a device and the tests run without one.
//
// A pack is a folder holding regioes.txt and one PNG per replaced region:
//
//     <pack>/<group>/<key>.png      key = 16 lowercase hex digits
//
// regioes.txt starts with the line "version 1". Every other line declares a grid
// of regions inside one texture:
//
//     <group> <texW> <texH> <x> <y> <w> <h> <cellW> <cellH> <linear|nearest> [parcial]
//
// (x, y, w, h) is a texel rectangle of a texW x texH texture, cut into cellW x
// cellH cells; each cell is one region. The cells tile the rectangle exactly, and the
// rectangle lies inside the texture. The numbers are texel counts of any value, e.g.
// 22 x 24 cells. '#' starts a comment. The optional eleventh field, parcial, marks the
// cells of its line as readable in part (see below); any other eleventh field is refused.
//
// A texture is at most 1024 texels on each side, and a pack declares at most 4096
// regions in all. A line over either limit is skipped with a warning, like any other
// bad line. A group name may not be a Windows device name (CON, NUL, COM1..COM9,
// LPT1..LPT9, in any case), because the group is a folder name.
//
// A region is a whole cell, and it is replaced or captured when a sprite reads the whole
// cell: the sprite's texel rectangle must equal the cell's. A sprite that spans more than
// one cell keeps the PS2 texels. A sprite that reads part of a cell keeps them too, and the
// cell is neither read nor captured for it, unless the cell is marked parcial and its texture
// is indexed. Then the cell is replaced for that sprite under the same key (the whole cell's
// texels), and the sprite samples only the texels it reads. Capture writes whole cells only:
// a part read of a parcial cell captures the whole cell. A parcial cell gives way when a cell
// of the same texture has exactly the texels the sprite reads: that whole cell takes the
// sprite, whichever of the two comes first in the file, and the parcial one is neither read
// nor captured for it.
//
// A region's key is FNV-1a 64 over its own RGBA8 texels, as the texture cache
// expands them (alpha on the GS scale, 0..0x80). The same art found at another
// place in a texture therefore has the same key, and a texel outside the region
// does not change it.
//
// The PNG carries a one-texel border on every side, scaled like the rest: a
// region of w x h texels is stored as (w+2)*S x (h+2)*S, S = 2, 4 or 8, and the
// region proper starts at (S, S).
#pragma once

#include "gfx/gs/gs_button_icons.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace dq8::gfx {

// Hashing block size, in texels. A region need not be a multiple of it.
inline constexpr uint32_t kTexturePackTileSize = 16u;
// Texels of border that every PNG carries around its region.
inline constexpr uint32_t kTexturePackBorder = 1u;
// Largest texture side a pack may declare, in texels: the GS limit.
inline constexpr uint32_t kTexturePackMaxTextureSide = 1024u;
// Most regions a pack may declare, over all of regioes.txt. One 1024x1024 texture cut
// into 16x16 cells makes exactly this many.
inline constexpr uint32_t kTexturePackMaxRegions = 4096u;

// The regions a pack declares when its folder has no regioes.txt (a clean install). This is
// the text of tools/hdtex/regioes.txt, the copy the upscaler writes; a test keeps them equal.
inline constexpr std::string_view kTexturePackBuiltinRegions =
    "version 1\n"
    "retratos 256 128 0 0 96 96 48 48 nearest\n"
    "paineis 256 512 0 0 256 128 32 32 nearest\n"
    "paineis 256 512 60 128 98 90 98 30 nearest\n"
    "paineis 256 512 158 158 98 30 98 30 nearest\n"
    "paineis 256 512 0 182 40 18 40 18 nearest\n"
    "paineis 256 512 0 200 50 18 50 18 nearest\n"
    "paineis 256 512 0 272 128 18 128 18 nearest\n"
    "paineis 256 128 0 0 128 128 32 32 nearest\n"
    "paineis 256 128 224 0 32 12 16 6 nearest parcial\n"
    "paineis 256 128 128 0 56 60 56 60 nearest\n"
    "paineis 256 128 96 0 48 48 48 48 nearest\n"
    "paineis 256 128 144 48 48 48 48 48 nearest\n"
    "paineis 256 128 132 96 48 16 24 8 nearest\n"
    "paineis 256 128 208 56 48 24 24 24 nearest parcial\n"
    "paineis 256 128 0 98 56 30 28 30 nearest parcial\n"
    "paineis 256 128 56 102 36 24 36 24 nearest parcial\n"
    "paineis 256 128 208 104 24 24 24 24 nearest parcial\n"
    "paineis 256 128 180 108 26 8 26 8 nearest parcial\n"
    "paineis 256 128 220 22 10 14 10 14 nearest parcial\n"
    "paineis 512 256 256 128 256 128 256 128 nearest\n"
    "paineis 256 256 0 0 256 48 64 48 linear\n"
    "paineis 256 256 0 48 256 208 256 208 linear\n"
    "icones 256 256 0 0 256 256 32 32 linear\n"
    "moedas 256 256 80 68 16 40 16 20 linear\n"
    "glifos 256 256 0 112 154 48 22 24 linear\n"
    "glifos 256 256 0 160 242 96 22 24 linear\n"
    "paineis 256 256 0 128 128 128 32 32 nearest parcial\n"
    "botoes 256 256 0 20 88 22 22 22 linear\n"
    "mapas 512 512 0 0 512 448 512 448 linear parcial\n"
    "mapaicones 128 128 0 0 40 32 40 32 nearest parcial\n"
    "mapaicones 128 128 0 32 96 96 32 32 nearest parcial\n"
    "marcador 64 64 0 0 64 64 32 32 linear parcial\n"
    "paineis 256 256 0 0 128 128 32 32 nearest parcial\n"
    "paineis 128 128 0 0 128 128 32 32 nearest parcial\n"
    "paineis 256 128 0 0 256 128 256 128 nearest parcial\n"
    "paineis 256 256 0 0 256 256 256 256 nearest parcial\n"
    "paineis 256 512 0 0 256 384 256 384 nearest parcial\n"
    "paineis 512 256 0 128 256 128 256 128 nearest parcial\n"
    "mapaicones 128 128 0 0 128 128 128 128 nearest parcial\n"
    "mapaicones 128 64 0 0 128 64 128 64 nearest parcial\n"
    "mapaicones 512 256 0 0 512 256 512 256 linear parcial\n"
    "icones 32 32 0 0 32 32 32 32 linear\n"
    "retratos 512 512 0 0 288 288 48 48 nearest parcial\n";

// A texel rectangle, half open like GsRegion: [x0, x1) x [y0, y1).
struct GsTexturePackRect {
    uint32_t x0 = 0u;
    uint32_t y0 = 0u;
    uint32_t x1 = 0u;
    uint32_t y1 = 0u;

    bool empty() const { return x1 <= x0 || y1 <= y0; }
    uint32_t width() const { return empty() ? 0u : x1 - x0; }
    uint32_t height() const { return empty() ? 0u : y1 - y0; }
};

enum class GsTexturePackFilter : uint8_t {
    Linear,
    Nearest,
};

// One declared region: a cell of a grid in regioes.txt.
struct GsTexturePackCell {
    std::string group;
    uint32_t textureWidth = 0u;
    uint32_t textureHeight = 0u;
    GsTexturePackRect rect;
    GsTexturePackFilter filter = GsTexturePackFilter::Linear;
    // The line carries the parcial mark: a sprite that reads part of the cell may replace
    // it, in an indexed texture, unless a whole cell of the texture has exactly the texels
    // it reads (see the header comment). The key is still the whole cell's.
    bool partial = false;
    uint32_t line = 0u;  // 1-based line of regioes.txt that declared it
};

// Hash of the 16x16 block whose top-left texel is (x, y) in a tightly packed RGBA8
// image of width x height texels; a block at the right or bottom edge is clipped.
// Each row of the block is fed as little-endian 64-bit words into XXH64-style rounds
// (add, rotate, multiply). A partial last word of a row is zero-padded and tagged
// with its byte count, and the result gets the XXH64 avalanche. A block whose top-left
// texel lies outside the image hashes no bytes. The hashTile of sdlgpu_textures.cpp,
// GsTextureCache hashes its tiles with this same function, so a region's key can be
// taken from the tile hashes the cache already holds.
uint64_t gsTexturePackTileHash(const uint8_t *rgba, uint32_t width, uint32_t height,
                               uint32_t x, uint32_t y);

// Key of a region. rgba holds width x height RGBA8 texels, row after row, and
// must hold at least width * height * 4 bytes. Any size is accepted.
//
// The key is byte-wise FNV-1a 64 (offset 1469598103934665603, prime
// 1099511628211) over: width as u32 little-endian, height as u32 little-endian,
// then the gsTexturePackTileHash of every 16x16 block in row order, each as u64
// little-endian.
uint64_t gsTexturePackRegionKey(const uint8_t *rgba, uint32_t width, uint32_t height);

// The same key from the tile hashes of the region's 16x16 blocks, in row order. tiles
// holds ceil(width / 16) * ceil(height / 16) values, each gsTexturePackTileHash of its
// block within the region. gsTexturePackRegionKey(rgba, w, h) equals this applied to
// the hashes of rgba.
uint64_t gsTexturePackRegionKeyFromTiles(uint32_t width, uint32_t height, const uint64_t *tiles);

// The key as 16 lowercase hex digits, e.g. "0123456789abcdef".
std::string gsTexturePackKeyName(uint64_t key);

// <root>/<group>/<key>.png
std::filesystem::path gsTexturePackPngPath(const std::filesystem::path &root,
                                           std::string_view group, uint64_t key);

// The group of the button-style variant of a region of `group`, for `style`: "mapas_xbox" or
// "mapas_nintendo" for the group "mapas" in the Xbox or Nintendo style. Empty for Original, and
// for every other group, which have no variant. A variant has the base's key, so
// <root>/mapas_xbox/<key>.png replaces the region that <root>/mapas/<key>.png replaces.
std::string gsTexturePackVariantGroup(std::string_view group, GsButtonIcons style);

// Scale S of a PNG that holds a region of regionWidth x regionHeight texels with
// its border, i.e. pngWidth x pngHeight == (w+2)*S x (h+2)*S. Returns 2, 4 or 8,
// or 0 when the size fits none of them (or the region is empty).
uint32_t gsTexturePackScale(uint32_t regionWidth, uint32_t regionHeight,
                            uint32_t pngWidth, uint32_t pngHeight);

// The width and height a PNG declares in its IHDR chunk, read from the first 24 bytes of
// the file (`data` holds `size` bytes, at least 24 to be read). False when those bytes do
// not start with the PNG signature and an IHDR of 13 bytes, or when the size is zero.
bool gsTexturePackPngSize(const uint8_t *data, size_t size, uint32_t &width, uint32_t &height);

// PNG alpha 0..255 to GS alpha 0..0x80, rounded to nearest: 255 becomes 0x80
// (opaque) and 0 stays 0.
uint8_t gsTexturePackAlphaFromPng(uint8_t alpha);

// Converts the alpha byte of each of pixelCount RGBA8 pixels in place.
void gsTexturePackAlphaFromPngRgba(uint8_t *rgba, size_t pixelCount);

// The regions a pack declares, looked up by texture size and texel rectangle.
class GsTexturePackIndex {
public:
    // Replaces the index with the regions declared in `text` (the contents of
    // regioes.txt). Returns false, with `error` set, when the first line is not
    // "version 1" or when the text does not fit in memory. A bad data line is skipped
    // and described in `warnings`, and so is a line that would go over the texture
    // side or region-count limit. The caller decides how to show the warnings.
    bool parse(std::string_view text, std::vector<std::string> &warnings, std::string &error);

    // Reads regionsFile and parses it as parse() does. Returns false, with `error`
    // set, when the file cannot be opened or read. Never throws for a path that the
    // ANSI code page cannot represent.
    bool load(const std::filesystem::path &regionsFile, std::vector<std::string> &warnings,
              std::string &error);

    void clear();

    // Every declared region, in file order.
    const std::vector<GsTexturePackCell> &cells() const { return m_cells; }

    // Every declared region of a textureWidth x textureHeight texture that contains
    // `rect` (texels, half open), in file order. Empty when none does.
    std::vector<const GsTexturePackCell *> candidates(uint32_t textureWidth,
                                                      uint32_t textureHeight,
                                                      const GsTexturePackRect &rect) const;

    // The first candidate for which `accept` returns true. The caller passes the
    // key check there: expand the cell's texels, compute gsTexturePackRegionKey and
    // test that the PNG exists. Without `accept` the first candidate is returned.
    // nullptr when no candidate qualifies.
    const GsTexturePackCell *find(
        uint32_t textureWidth, uint32_t textureHeight, const GsTexturePackRect &rect,
        const std::function<bool(const GsTexturePackCell &)> &accept = {}) const;

private:
    // parse() without the out-of-memory guard.
    bool parseText(std::string_view text, std::vector<std::string> &warnings, std::string &error);

    std::vector<GsTexturePackCell> m_cells;
    // Indices into m_cells, grouped by texture size: (width << 32) | height.
    std::unordered_map<uint64_t, std::vector<uint32_t>> m_bySize;
};

} // namespace dq8::gfx
