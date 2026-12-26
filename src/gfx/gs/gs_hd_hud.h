// Higher-density replacement for the HUD atlas: the 256x256 PSMT8 texture that
// holds the menu's digits and labels, or the 18px digits and words, or the
// 256x512 texture of the pre-drawn titles and text, depending on which of its
// contents is bound at the same address. Only the declared text cells are
// re-rendered from a TrueType font, at four times the density. Every other texel
// is the original art enlarged by nearest neighbour.
//
// No graphics API here: the texture cache decides which content it is (by the
// hash of its cells) and uploads what hdHudUpscale returns. The font bytes are
// read from the system at run time; no game art is embedded. Colours, alpha and
// every box are measured from the atlas the caller passes in.
#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace dq8::gfx {

// Width of every set's atlas, and the Menu and Text18 height.
inline constexpr uint32_t kHdHudAtlasSize = 256u;
// Height of the Titles atlas. hdHudAtlasHeight gives each set's height.
inline constexpr uint32_t kHdHudTitlesAtlasHeight = 512u;
inline constexpr uint32_t kHdHudScale = 4u;
// Width of the output. Its height is kHdHudScale times the set's atlas height.
inline constexpr uint32_t kHdHudOutSize = kHdHudAtlasSize * kHdHudScale; // 1024
// The game's CLUT is opaque at 0x7F. The output alpha runs to 0x80, the GS scale.
inline constexpr uint32_t kHdHudAlphaOpaqueIn = 0x7Fu;
inline constexpr uint32_t kHdHudAlphaMax = 0x80u;
// Texels at or above this luma (3:6:1 weighted mean, 0 to 255) are the bright
// layer of a cell; those below it are the dark layer.
inline constexpr int kHdHudBrightLuma = 100;

enum class HdHudSet : uint8_t {
    Menu,   // dark and bright digits and the HP, MP and Lv: labels
    Text18, // 18px digits and the HP, MP, Ex: and Lv: words
    Titles, // the pre-drawn item, menu and phrase text, 256 x 512
};

// How a cell's ink is layered.
enum class HdHudLayers : uint8_t {
    // One colour, antialiased in the atlas and not shadowed. The glyph fills
    // the measured total box.
    Single,
    // Bright fill inside a dark outline. The glyph fills the bright box, and
    // the dark layer is the bright glyph dilated by the set's outline radius.
    Outline,
    // Bright fill over a dark copy of itself offset by the set's measured
    // shadow. The glyph fills the bright box; the dark copy is the same glyph
    // moved by the offset.
    Shadow,
};

// One declared cell: its rectangle in atlas texels, [x, x + w) x [y, y + h).
struct HdHudCell {
    uint32_t x = 0u;
    uint32_t y = 0u;
    uint32_t w = 0u;
    uint32_t h = 0u;
    const char *text = ""; // ASCII; the glyph is drawn from these characters
    HdHudLayers layers = HdHudLayers::Single;
};

// A rectangle of atlas texels, [x, x + w) x [y, y + h).
struct HdHudRect {
    uint32_t x = 0u;
    uint32_t y = 0u;
    uint32_t w = 0u;
    uint32_t h = 0u;
};

// The atlas as RGBA8, row by row from the top, with alpha as the game's CLUT
// gives it (0x7F opaque). Not owned. The width is kHdHudAtlasSize and the height
// hdHudAtlasHeight of the set it is given to; any other size is refused.
struct HdHudSource {
    std::span<const uint8_t> rgba;
    uint32_t width = kHdHudAtlasSize;
    uint32_t height = kHdHudAtlasSize;
};

struct HdHudRgb {
    uint8_t r = 0u;
    uint8_t g = 0u;
    uint8_t b = 0u;
};

// An ink box in atlas texels, continuous coordinates: texel i spans [i, i + 1).
// A partly covered outer texel moves its edge in by the uncovered share.
struct HdHudBox {
    bool present = false;
    double left = 0.0;
    double top = 0.0;
    double right = 0.0;
    double bottom = 0.0;
};

struct HdHudCellMeasure {
    HdHudBox total;  // every texel with alpha above 0
    HdHudBox light;  // bright layer; the total box when the cell is not layered
    HdHudBox dark;   // dark layer; the total box for Outline, shifted for Shadow
    // The cell's colour (Single), or the set's bright colour (layered): the
    // mode of the solid bright texels of all the set's layered cells.
    HdHudRgb ink;
    HdHudRgb darkColour;
    bool layered = false;  // the cell has both a bright and a dark layer
    bool hasDark = false;  // the dark layer is drawn
};

struct HdHudMeasure {
    bool ok = false; // false for a bad atlas
    std::vector<HdHudCellMeasure> cells; // declaration order
    // The set's shadow offset in atlas texels, from its Shadow cells; zero when
    // the set has none.
    int shadowDx = 0;
    int shadowDy = 0;
    // Reach of an Outline cell's dark layer past the bright glyph, in atlas
    // texels: the mean margin between the light and total boxes of the set's
    // Outline cells, clamped to 0 through 2. Zero when the set has none.
    double outlineRadius = 0.0;
};

// The height in texels of a set's atlas: kHdHudTitlesAtlasHeight for Titles,
// kHdHudAtlasSize for Menu and Text18.
uint32_t hdHudAtlasHeight(HdHudSet set);

// Measures every declared cell of the set. Empty for a bad atlas.
HdHudMeasure hdHudMeasure(HdHudSet set, const HdHudSource &atlas);

enum class HdHudStatus : uint8_t {
    Ok,
    // Not an RGBA atlas of the set's size (256 x 256, or 256 x 512 for Titles).
    BadSource,
    // No usable font. Nothing is drawn: the caller keeps the original art.
    NoFont,
};

enum class HdHudCellSource : uint8_t {
    Font,     // the glyph is drawn in the cell
    Original, // not drawn (its box or glyph failed): the enlarged original
};

struct HdHudResult {
    HdHudStatus status = HdHudStatus::BadSource;
    uint32_t width = 0u;
    uint32_t height = 0u;
    // RGBA8, rows from the top: 1024 wide, and kHdHudScale times the set's atlas
    // height tall (1024 x 1024 for Menu and Text18, 1024 x 2048 for Titles).
    // Origin (0, 0) is atlas texel (0, 0), and each atlas texel covers four by
    // four output texels. Every
    // declared cell keeps a one-texel frame of transparent output texels, and
    // every transparent texel takes the colour of its nearest visible texel.
    // Empty unless status is Ok.
    std::vector<uint8_t> rgba;
    std::vector<HdHudCellSource> cells; // declaration order
};

// Re-renders the declared cells of the set. The font is the bytes of a
// TrueType file, not owned. The atlas is not checked against the known hashes:
// hdHudRecognise does that.
HdHudResult hdHudUpscale(HdHudSet set, const HdHudSource &atlas,
                         std::span<const uint8_t> font);

// The declared cells of a set, in declaration order.
std::span<const HdHudCell> hdHudCells(HdHudSet set);

// Regions a set never replaces: button icons, the coins, the windows and the
// cursor, and for Titles the panels above the text and the other textures below
// it. They are listed in atlas texels.
std::span<const HdHudRect> hdHudReserved(HdHudSet set);

// Whether the texel rectangle [minU, maxU] x [minV, maxV], both ends inclusive,
// lies inside one declared cell of the set and touches no reserved region. V
// may run to the set's atlas height, so Titles accepts rows past 255.
bool hdHudRectInsideCell(HdHudSet set, uint32_t minU, uint32_t maxU,
                         uint32_t minV, uint32_t maxV);

// FNV-1a over the RGBA texels of the set's declared cells, in declaration order,
// each cell's rectangle first. Zero for a bad atlas.
uint64_t hdHudSetHash(HdHudSet set, const HdHudSource &atlas);

struct HdHudKnownHash {
    HdHudSet set;
    uint64_t hash;
};

// Set hashes of the HUD contents, as hdHudSetHash computes them over the game's
// atlas.
inline constexpr HdHudKnownHash kHdHudKnownHashes[] = {
    {HdHudSet::Menu, 0xb8860d8f5f51532bull},
    {HdHudSet::Text18, 0xd4f076dd67be4cd0ull},
    {HdHudSet::Titles, 0x842622c90e53a3e8ull},
};

// The set whose known hash the atlas matches, if any. Only the sets whose atlas
// height is the atlas's height are tried.
std::optional<HdHudSet> hdHudRecognise(const HdHudSource &atlas);

struct HdHudFontFile {
    std::vector<uint8_t> bytes; // empty if none was usable
    std::string path;           // the file the bytes came from, "<built-in>", or empty
};

// Reads the first usable of seguisb.ttf, trebucbd.ttf and arialbd.ttf from
// %SystemRoot%\Fonts. The environment variable DQ8_HD_HUD_FONT_FILE, when set,
// is the only candidate tried. When no candidate serves and the variable is
// unset, the built-in Liberation Sans Bold is used if this build has it (Linux).
HdHudFontFile hdHudLoadFont();

} // namespace dq8::gfx
