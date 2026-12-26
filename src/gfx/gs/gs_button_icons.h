// Replacement art for the controller button atlas. The PS2 face and shoulder
// glyphs in the 256x256 PSMT8 texture are overwritten, cell by cell, with
// Xbox- or Nintendo-style buttons drawn procedurally.
//
// No graphics API here: the texture cache decides when a texture is the atlas
// and uploads what this file returns.
#pragma once

#include <cstdint>
#include <vector>

namespace dq8::gfx {

enum class GsButtonIcons : uint8_t {
    Original,
    Xbox,
    Nintendo,
};

// The atlas is identified by the hashes GsTextureCache computes for it: the
// 8-bit indices and the palette window they resolve through. A texture built
// from a render target has no texel hash, so its texel identity is zero; then
// the palette and the atlas's own base address (TBP0) identify it instead.
inline constexpr uint32_t kButtonAtlasWidth = 256u;
inline constexpr uint32_t kButtonAtlasHeight = 256u;
inline constexpr uint64_t kButtonAtlasTexelIdentity = 0x6677c89d860b5abdull;
inline constexpr uint64_t kButtonAtlasClutIdentity = 0xfb308dca971d6574ull;
inline constexpr uint32_t kButtonAtlasTbp0 = 0x2a00u;

// One replaced cell: its rectangle in the atlas and RGBA8 texels, row by row.
// Alpha runs from 0 to 0x80, where 0x80 is opaque as on the GS. The texels are
// returned for the whole cell, transparent ones included, so a cell overwrites
// the PS2 art completely.
struct GsButtonIcon {
    uint32_t x = 0u;
    uint32_t y = 0u;
    uint32_t width = 0u;
    uint32_t height = 0u;
    std::vector<uint8_t> rgba;
};

// The eight cells, in this order: circle, triangle, square and cross (the face
// buttons, left to right), then L2, L1, R1 and R2. Original returns nothing, so
// the atlas stays as the game made it.
std::vector<GsButtonIcon> gsButtonIcons(GsButtonIcons style);

// HD version of the same drawing, sampled at `scale` HD texels per native texel.
// Each icon covers its slot plus a one-texel transparent border, so its image
// starts at native texel (x - 1, y - 1) and may begin outside the atlas. The
// face slots are the 22x22 cells of gsButtonIcons; the shoulder slots are 32x20,
// with the 22x20 bar centred in each. Original returns nothing, and so does a
// scale outside kButtonIconHdMinScale..kButtonIconHdMaxScale.
inline constexpr uint32_t kButtonIconHdMinScale = 2u;
inline constexpr uint32_t kButtonIconHdMaxScale = 8u;

// One HD cell. x, y, width and height give the slot in native atlas texels,
// without the border. The image is imageWidth x imageHeight HD texels, RGBA8
// row by row, with the alpha rules of GsButtonIcon. imageWidth is
// (width + 2) * scale and imageHeight is (height + 2) * scale.
struct GsButtonIconHd {
    uint32_t x = 0u;
    uint32_t y = 0u;
    uint32_t width = 0u;
    uint32_t height = 0u;
    uint32_t scale = 0u;
    uint32_t imageWidth = 0u;
    uint32_t imageHeight = 0u;
    std::vector<uint8_t> rgba;
};

// The eight HD cells, in the order of gsButtonIcons.
std::vector<GsButtonIconHd> gsButtonIconsHd(GsButtonIcons style, uint32_t scale);

// Name for logs: "original", "xbox" or "nintendo".
const char *gsButtonIconsName(GsButtonIcons style);

} // namespace dq8::gfx
