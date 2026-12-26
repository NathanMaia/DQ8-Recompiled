// Higher-density replacement for the game's text atlas. The 506x208 region of
// the 512x512 atlas is a grid of 23 x 8 cells, 22 x 26 texels each. Every cell
// that holds a known character is re-rendered from a TrueType font at four
// times the texel density, so the text is sharp without post-processing.
//
// No graphics API here: the texture cache decides when a texture is this
// atlas and uploads what hdFontUpscale returns. The font bytes are read from
// the system at run time, or on Linux from the bundled Liberation fonts; no game
// art is embedded.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace dq8::gfx {

// Grid geometry. The output is the same grid at kHdFontScale times the density.
inline constexpr uint32_t kHdFontCols = 23u;
inline constexpr uint32_t kHdFontRows = 8u;
inline constexpr uint32_t kHdFontCellW = 22u;
inline constexpr uint32_t kHdFontCellH = 26u;
inline constexpr uint32_t kHdFontRegionW = kHdFontCols * kHdFontCellW; // 506
inline constexpr uint32_t kHdFontRegionH = kHdFontRows * kHdFontCellH; // 208
inline constexpr uint32_t kHdFontScale = 4u;
inline constexpr uint32_t kHdFontOutW = kHdFontRegionW * kHdFontScale; // 2024
inline constexpr uint32_t kHdFontOutH = kHdFontRegionH * kHdFontScale; // 832
// Alpha runs from 0 to 0x80, where 0x80 is opaque as on the GS.
inline constexpr uint32_t kHdFontAlphaMax = 0x80u;

// How the atlas stores its indices. Byte: one index per byte, a value of 16 or
// more is transparent. Nibble: two per byte, the low nibble is the left texel
// (the GS PSMT4 layout).
enum class HdFontIndexFormat : uint8_t {
    Byte,
    Nibble,
};

// The atlas the region is read from. The buffer is not owned and must hold
// every row up to the bottom of the region.
struct HdFontSource {
    std::span<const uint8_t> atlas;
    uint32_t atlasWidth = 512u; // texels per atlas row
    uint32_t originX = 0u;      // region origin inside the atlas
    uint32_t originY = 0u;
    HdFontIndexFormat format = HdFontIndexFormat::Byte;
};

// One palette entry. Alpha is on the GS scale, 0 to 0x80.
struct HdFontPaletteEntry {
    uint8_t r = 0u;
    uint8_t g = 0u;
    uint8_t b = 0u;
    uint8_t a = 0u;
};

using HdFontPalette = std::array<HdFontPaletteEntry, 16>;

// Font file bytes, not owned. Either may be empty. The secondary font is used
// for characters the primary one lacks (seguisym.ttf in practice).
struct HdFontFaces {
    std::span<const uint8_t> primary;
    std::span<const uint8_t> symbols;
};

// The ink box of one cell in cell texel coordinates, 0 to 22 across and 0 to
// 26 down. Edges are fractional: a partly covered outer texel moves the edge
// into that texel by the uncovered share.
struct HdFontInk {
    bool present = false;
    float left = 0.0f;
    float top = 0.0f;
    float right = 0.0f;
    float bottom = 0.0f;
};

enum class HdFontStatus : uint8_t {
    Ok,
    // The source does not fit its buffer, or the atlas width is unusable.
    BadSource,
    // Visible palette entries disagree on colour. The atlas is refused.
    PaletteMultiColour,
};

// What produced the pixels of one cell.
enum class HdFontCellSource : uint8_t {
    Empty,   // no ink in the original cell: transparent
    Font,    // glyph from the primary font
    Symbols, // glyph from the secondary font
    Copy,    // the original cell, enlarged; uncertain or unknown character
};

struct HdFontCell {
    // 0 for an uncertain or empty slot in the layout.
    char32_t codepoint = 0;
    HdFontCellSource source = HdFontCellSource::Copy;
};

struct HdFontResult {
    HdFontStatus status = HdFontStatus::BadSource;
    uint32_t width = 0u;
    uint32_t height = 0u;
    // RGBA8 rows, top to bottom. Alpha is on the GS scale, 0 to 0x80.
    std::vector<uint8_t> rgba;
    // Row-major, kHdFontCols per row. Empty unless status is Ok.
    std::vector<HdFontCell> cells;
};

// Character of one cell in the layout, or 0 when it is uncertain or the
// position is outside the grid.
char32_t hdFontCellCodepoint(uint32_t col, uint32_t row);

// Ink boxes of all cells, row-major, kHdFontCols per row. Empty for a bad
// source. Colour is not checked here.
std::vector<HdFontInk> hdFontMeasureInk(const HdFontSource &source,
                                        const HdFontPalette &palette);

// Re-renders the region. Every metric (the glyph scale and each face's width
// cap) is computed from this region alone, so two planes with different
// drawings each get their own. Never fails on bad font bytes: such cells are
// copied.
HdFontResult hdFontUpscale(const HdFontSource &source,
                           const HdFontPalette &palette,
                           const HdFontFaces &faces);

// FNV-1a over the region's texel indices, row by row, and the palette. The
// same texels in another atlas layout or index format hash the same. Returns
// 0 for a bad source.
uint64_t hdFontRegionHash(const HdFontSource &source,
                          const HdFontPalette &palette);

// Region hashes (hdFontRegionHash, palette included) of the game's text atlas
// as its draws read it. The dialogue draws it as PSMT4HH with CLUT 0x3fd0; the
// menu draws it as PSMT4HL with CLUT 0x3fc0. Each format reads its own nibble
// of the words and each palette differs, so each has its own hash. Another
// atlas keeps the PS2 art. Captured from the traces with DQ8_GFX_REPLAY_HD_FONT=1.
inline constexpr uint64_t kHdFontKnownHashes[] = {
    0xc645ae4525697fb6ull, // dialogue: PSMT4HH, CLUT 0x3fd0
    0xb00a6e781f076fd3ull, // menu: PSMT4HL, CLUT 0x3fc0
};

// Font files read from the system.
struct HdFontFileSet {
    std::vector<uint8_t> primary;
    std::vector<uint8_t> symbols;
    std::string primaryPath; // the file primary came from, "<built-in>", or empty
};

// Reads the primary font from %SystemRoot%\Fonts, trying cambriab.ttf,
// timesbd.ttf, palab.ttf, cambria.ttc and times.ttf in that order. The
// environment variable DQ8_HD_FONT_FILE, when set, is the only primary tried.
// The secondary font is %SystemRoot%\Fonts\seguisym.ttf. A file is kept only
// if it is a usable font: it opens, and A, a and 0 each have an outline. A
// candidate that fails is skipped and the next one is tried. A missing,
// unreadable or unusable file leaves its field empty. When no candidate
// serves and DQ8_HD_FONT_FILE is unset, the built-in Liberation Serif Bold
// is the primary, if this build has it (Linux); a bad DQ8_HD_FONT_FILE never
// falls back to it.
HdFontFileSet hdFontLoadFiles();

// Liberation Serif Bold and Liberation Sans Bold from thirdparty/liberation-fonts,
// compiled into Linux builds only. Empty elsewhere. They are the last resort in
// hdFontLoadFiles and hdHudLoadFont.
std::span<const uint8_t> hdFontBuiltinSerifBold();
std::span<const uint8_t> hdFontBuiltinSansBold();

// Whole file as bytes; empty on any failure.
std::vector<uint8_t> hdFontReadFile(const std::string &path);

// Whether the bytes are a font the upscaler can use: they open, and A, a and 0
// each have an outline. Empty bytes are not usable.
bool hdFontUsable(std::span<const uint8_t> bytes);

// Coverage of a string, one byte per texel (0 to 255), outW by outH. The ink
// box of the whole string (glyph boxes at their pen positions, no kerning) is
// fitted exactly into the box (left, top, right, bottom), in mask texels; the
// box may be fractional. A character the font has no outline for makes the
// result not ok, except a space, so the caller can keep the original art. Also
// not ok for an unusable font, an empty string, a box with no width or height,
// or a mask over 4096 texels on either side.
struct HdFontTextMask {
    bool ok = false;
    uint32_t width = 0u;
    uint32_t height = 0u;
    std::vector<uint8_t> alpha; // row-major, width * height
};

HdFontTextMask hdFontTextMask(std::span<const uint8_t> font,
                              std::u32string_view text, double left,
                              double top, double right, double bottom,
                              uint32_t outW, uint32_t outH);

} // namespace dq8::gfx
