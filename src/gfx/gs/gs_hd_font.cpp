#include "gfx/gs/gs_hd_font.h"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <limits>
#include <utility>

// Dear ImGui's copy of stb_truetype (see src/gfx/CMakeLists.txt). STBTT_STATIC
// keeps every symbol private to this file, so it cannot clash with the copy
// compiled into the menu.
#define STBTT_STATIC
#define STB_TRUETYPE_IMPLEMENTATION
#include "imstb_truetype.h"

#if defined(DQ8_HD_EMBEDDED_FONTS)
// Generated from thirdparty/liberation-fonts by src/gfx/CMakeLists.txt (Linux).
extern const unsigned char kHdFontSerifBoldData[];
extern const unsigned int kHdFontSerifBoldData_size;
extern const unsigned char kHdFontSansBoldData[];
extern const unsigned int kHdFontSansBoldData_size;
#endif

namespace dq8::gfx {

namespace {

constexpr uint32_t kCells = kHdFontCols * kHdFontRows;
constexpr uint32_t kOutCellW = kHdFontCellW * kHdFontScale; // 88
constexpr uint32_t kOutCellH = kHdFontCellH * kHdFontScale; // 104
// Every cell keeps a one-texel frame transparent. Ink therefore stays in
// [kFrame, cell size - kFrame] of the cell, in cell texels. Ink that touches
// the left frame is first moved right, by up to one texel, when the cell has
// room for it; only what is left over is cut.
constexpr double kFrame = 1.0;
// A letter or digit may be stretched to at most this many times the median
// width ratio of the letters and digits its face draws, so a narrow glyph such
// as I does not turn into a bar. Each face has its own cap.
constexpr double kWidthCap = 1.2;
constexpr uint64_t kMaxFontBytes = 128ull * 1024ull * 1024ull;

// Character of each cell, row-major: 8 rows of 23. 0 is an uncertain or empty
// slot; those cells keep the original art. Missing trailing entries are 0.
//
// Positions read off the atlas. Row 3: OE, the em dash and oe are in columns
// 19 to 21; column 22 is uncertain. Row 4: column 3 is uncertain. Row 6: the
// quotes and dashes in columns 5 to 11 are uncertain; the arrows, star, ※ and
// U+266A follow in columns 12 to 22 (column 21 is the tilde).
constexpr char32_t kLayout[kHdFontRows][kHdFontCols] = {
    {U' ', U'!', U'#', U'$', U'%', U'&', U'\'', U'(', U')', U'*', U'+', U',',
     U'-', U'.', U'/', U'0', U'1', U'2', U'3', U'4', U'5', U'6', U'7'},
    {U'8', U'9', U':', U';', U'<', U'=', U'>', U'?', U'A', U'B', U'C', U'D',
     U'E', U'F', U'G', U'H', U'I', U'J', U'K', U'L', U'M', U'N', U'O'},
    {U'P', U'Q', U'R', U'S', U'T', U'U', U'V', U'W', U'X', U'Y', U'Z', U'[',
     U']', U'_', U'a', U'b', U'c', U'd', U'e', U'f', U'g', U'h', U'i'},
    {U'j', U'k', U'l', U'm', U'n', U'o', U'p', U'q', U'r', U's', U't', U'u',
     U'v', U'w', U'x', U'y', U'z', U'{', U'}', U'\u0152', U'\u2014',
     U'\u0153', 0},
    {U'\u00AB', U'\u00B0', U'\u00B1', 0, U'\u00BB', U'\u00BF', U'\u00C0',
     U'\u00C1', U'\u00C2', U'\u00C4', U'\u00C7', U'\u00C8', U'\u00C9',
     U'\u00CA', U'\u00CB', U'\u00CC', U'\u00CD', U'\u00CE', U'\u00CF',
     U'\u00D1', U'\u00D2', U'\u00D3', U'\u00D4'},
    {U'\u00D6', U'\u00D9', U'\u00DA', U'\u00DB', U'\u00DC', U'\u00DF',
     U'\u00E0', U'\u00E1', U'\u00E2', U'\u00E4', U'\u00E7', U'\u00E8',
     U'\u00E9', U'\u00EA', U'\u00EB', U'\u00EC', U'\u00ED', U'\u00EE',
     U'\u00EF', U'\u00F1', U'\u00F2', U'\u00F3', U'\u00F4'},
    {U'\u00F6', U'\u00F9', U'\u00FA', U'\u00FB', U'\u00FC', 0, 0, 0, 0, 0, 0,
     0, U'\u2190', U'\u2192', U'\u2191', U'\u2193', U'\u2194', U'\u21D2',
     U'\u2606', U'\u2605', U'\u203B', U'~', U'\u266A'},
    {U'\u266B', U'\u25CB', U'\u25CF', U'\u25B3', U'\u25B2', U'\u25BD',
     U'\u25BC', U'\u25A1', U'\u25A0', U'\u00AE', U'\u2122', U'-', U'\u201D',
     U'\u00D5', U'\u00F5'},
};

struct Rgb {
    uint8_t r = 0u;
    uint8_t g = 0u;
    uint8_t b = 0u;
};

bool sameRgb(Rgb a, Rgb b) {
    return a.r == b.r && a.g == b.g && a.b == b.b;
}

constexpr uint32_t fourcc(char a, char b, char c, char d) {
    return (uint32_t(uint8_t(a)) << 24) | (uint32_t(uint8_t(b)) << 16) |
           (uint32_t(uint8_t(c)) << 8) | uint32_t(uint8_t(d));
}

uint32_t rd16(const uint8_t *p) {
    return (uint32_t(p[0]) << 8) | uint32_t(p[1]);
}

uint32_t rd32(const uint8_t *p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) |
           (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}

// ---------------------------------------------------------------------------
// Source region
// ---------------------------------------------------------------------------

bool regionFits(const HdFontSource &s) {
    if (s.atlas.empty() || s.atlasWidth == 0u)
        return false;
    if (s.format == HdFontIndexFormat::Nibble && (s.atlasWidth & 1u) != 0u)
        return false;
    if (uint64_t(s.originX) + kHdFontRegionW > s.atlasWidth)
        return false;
    const uint64_t rowBytes = s.format == HdFontIndexFormat::Nibble
                                  ? s.atlasWidth / 2u
                                  : s.atlasWidth;
    const uint64_t needed = rowBytes * (uint64_t(s.originY) + kHdFontRegionH);
    return s.atlas.size() >= needed;
}

uint8_t texelIndex(const HdFontSource &s, uint32_t x, uint32_t y) {
    const uint64_t ax = uint64_t(s.originX) + x;
    const uint64_t ay = uint64_t(s.originY) + y;
    if (s.format == HdFontIndexFormat::Byte)
        return s.atlas[static_cast<size_t>(ay * s.atlasWidth + ax)];
    const uint8_t packed =
        s.atlas[static_cast<size_t>(ay * (s.atlasWidth / 2u) + ax / 2u)];
    return (ax & 1u) ? static_cast<uint8_t>(packed >> 4)
                     : static_cast<uint8_t>(packed & 0x0Fu);
}

std::vector<uint8_t> decodeRegion(const HdFontSource &s) {
    std::vector<uint8_t> index(size_t(kHdFontRegionW) * kHdFontRegionH);
    for (uint32_t y = 0u; y < kHdFontRegionH; ++y)
        for (uint32_t x = 0u; x < kHdFontRegionW; ++x)
            index[size_t(y) * kHdFontRegionW + x] = texelIndex(s, x, y);
    return index;
}

// ---------------------------------------------------------------------------
// Palette
// ---------------------------------------------------------------------------

struct PaletteInfo {
    std::array<uint8_t, 16> alpha{}; // clamped to 0..0x80
    uint8_t alphaMax = 0u;
    Rgb colour{}; // RGB of the entry with the largest alpha
    bool multicolour = false;
};

PaletteInfo analysePalette(const HdFontPalette &palette) {
    PaletteInfo info;
    size_t best = 0u;
    for (size_t i = 0u; i < palette.size(); ++i) {
        info.alpha[i] = static_cast<uint8_t>(
            std::min<uint32_t>(palette[i].a, kHdFontAlphaMax));
        if (info.alpha[i] > info.alpha[best])
            best = i;
    }
    info.alphaMax = info.alpha[best];
    info.colour = Rgb{palette[best].r, palette[best].g, palette[best].b};

    bool seen = false;
    Rgb first{};
    for (size_t i = 0u; i < palette.size(); ++i) {
        if (info.alpha[i] == 0u)
            continue;
        const Rgb c{palette[i].r, palette[i].g, palette[i].b};
        if (!seen) {
            first = c;
            seen = true;
        } else if (!sameRgb(c, first)) {
            info.multicolour = true;
        }
    }
    return info;
}

uint8_t entryAlpha(const PaletteInfo &pal, uint8_t index) {
    return index < pal.alpha.size() ? pal.alpha[index] : 0u;
}

// Coverage of every texel: its alpha over the palette's largest alpha.
std::vector<float> coveragePlane(const std::vector<uint8_t> &index,
                                 const PaletteInfo &pal) {
    std::vector<float> cov(index.size(), 0.0f);
    if (pal.alphaMax == 0u)
        return cov;
    for (size_t i = 0u; i < index.size(); ++i)
        cov[i] = static_cast<float>(entryAlpha(pal, index[i])) /
                 static_cast<float>(pal.alphaMax);
    return cov;
}

// ---------------------------------------------------------------------------
// Ink measurement
// ---------------------------------------------------------------------------

struct Ink {
    bool present = false;
    double left = 0.0;
    double top = 0.0;
    double right = 0.0;
    double bottom = 0.0;
};

// Span of one axis from the largest coverage of each line. The first and last
// lines with ink give the edges; a partly covered line moves its edge inward
// by the uncovered share. A single line is centred on its coverage.
bool profileSpan(const double *profile, uint32_t n, double &lo, double &hi) {
    int first = -1;
    int last = -1;
    for (uint32_t i = 0u; i < n; ++i) {
        if (profile[i] > 0.0) {
            if (first < 0)
                first = static_cast<int>(i);
            last = static_cast<int>(i);
        }
    }
    if (first < 0)
        return false;
    if (first == last) {
        const double c = profile[first];
        lo = first + (1.0 - c) / 2.0;
        hi = first + (1.0 + c) / 2.0;
    } else {
        lo = first + (1.0 - profile[first]);
        hi = last + profile[last];
    }
    return true;
}

Ink measureCell(const std::vector<float> &cov, uint32_t col, uint32_t row) {
    double colMax[kHdFontCellW] = {};
    double rowMax[kHdFontCellH] = {};
    for (uint32_t y = 0u; y < kHdFontCellH; ++y) {
        const size_t base = size_t(row * kHdFontCellH + y) * kHdFontRegionW +
                            size_t(col) * kHdFontCellW;
        for (uint32_t x = 0u; x < kHdFontCellW; ++x) {
            const double v = cov[base + x];
            colMax[x] = std::max(colMax[x], v);
            rowMax[y] = std::max(rowMax[y], v);
        }
    }
    Ink ink;
    if (!profileSpan(colMax, kHdFontCellW, ink.left, ink.right))
        return ink;
    if (!profileSpan(rowMax, kHdFontCellH, ink.top, ink.bottom))
        return ink;
    ink.present = true;
    return ink;
}

// The measured box limited to the inside of the frame.
struct Target {
    double left = 0.0;
    double top = 0.0;
    double right = 0.0;
    double bottom = 0.0;

    bool empty() const { return !(right - left > 0.0 && bottom - top > 0.0); }
};

// Texels the ink moves right, off the left frame: at most one, and only as far
// as the cell has room on its right side. Ink left over is cut by clampToFrame.
double frameShift(const Ink &ink) {
    const double need = kFrame - ink.left;
    const double room = double(kHdFontCellW) - kFrame - ink.right;
    return std::max(0.0, std::min(need, room));
}

// The measured box moved by frameShift, then limited to the inside of the frame.
Target clampToFrame(const Ink &ink) {
    const double shift = frameShift(ink);
    Target t;
    t.left = std::max(ink.left + shift, kFrame);
    t.top = std::max(ink.top, kFrame);
    t.right = std::min(ink.right + shift, double(kHdFontCellW) - kFrame);
    t.bottom = std::min(ink.bottom, double(kHdFontCellH) - kFrame);
    return t;
}

// ---------------------------------------------------------------------------
// Font files
// ---------------------------------------------------------------------------

// Checks what stb_truetype reads without bounds checks, so a damaged or
// truncated file is refused before any of its tables are touched. stb itself
// makes no security guarantee; glyph outline bytes are not checked here.
bool validateCmap(const uint8_t *c, uint64_t len) {
    if (len < 4u)
        return false;
    const uint64_t count = rd16(c + 2);
    if (4u + 8u * count > len)
        return false;
    for (uint64_t i = 0u; i < count; ++i) {
        const uint64_t so = rd32(c + 4u + 8u * i + 4u);
        if (so + 2u > len)
            return false;
        const uint8_t *s = c + so;
        switch (rd16(s)) {
        case 0:
            if (so + 262u > len || so + rd16(s + 2) > len)
                return false;
            break;
        case 4: {
            if (so + 16u > len)
                return false;
            const uint64_t segX2 = rd16(s + 6);
            if (segX2 == 0u || (segX2 & 1u) != 0u)
                return false;
            if (so + 16u + 4u * segX2 > len)
                return false;
            // searchRange, entrySelector and rangeShift follow from the segment
            // count; a table that disagrees with them is refused.
            const uint64_t segs = segX2 / 2u;
            uint64_t pow2 = 1u;
            uint64_t entrySel = 0u;
            while (pow2 * 2u <= segs) {
                pow2 *= 2u;
                ++entrySel;
            }
            if (rd16(s + 8) != 2u * pow2 || rd16(s + 10) != entrySel ||
                rd16(s + 12) != segX2 - 2u * pow2)
                return false;
            const uint64_t endBase = so + 14u;
            const uint64_t startBase = so + 16u + segX2;
            const uint64_t rangeBase = so + 16u + 3u * segX2;
            for (uint64_t seg = 0u; seg < segX2 / 2u; ++seg) {
                const uint64_t start = rd16(c + startBase + 2u * seg);
                const uint64_t end = rd16(c + endBase + 2u * seg);
                const uint64_t ro = rd16(c + rangeBase + 2u * seg);
                if (ro != 0u && end >= start &&
                    rangeBase + 2u * seg + ro + 2u * (end - start) + 2u > len)
                    return false;
            }
            break;
        }
        case 6:
            if (so + 10u > len || so + 10u + 2u * uint64_t(rd16(s + 8)) > len)
                return false;
            break;
        case 12:
            if (so + 16u > len ||
                so + 16u + 12u * uint64_t(rd32(s + 12)) > len)
                return false;
            break;
        default:
            return false;
        }
    }
    return true;
}

// A TrueType sfnt at `off` whose tables all lie inside the buffer.
bool validateSfnt(std::span<const uint8_t> b, uint64_t off, int &numGlyphs) {
    const uint64_t size = b.size();
    if (off + 12u > size)
        return false;
    const uint8_t *base = b.data();
    const uint32_t version = rd32(base + off);
    if (version != 0x00010000u && version != fourcc('t', 'r', 'u', 'e'))
        return false;
    const uint64_t tables = rd16(base + off + 4u);
    if (off + 12u + 16u * tables > size)
        return false;

    struct Span {
        uint64_t off = 0u;
        uint64_t len = 0u;
        bool found = false;
    };
    Span head, maxp, hhea, loca, glyf, cmap;
    const struct {
        uint32_t tag;
        Span *span;
    } wanted[] = {
        {fourcc('h', 'e', 'a', 'd'), &head}, {fourcc('m', 'a', 'x', 'p'), &maxp},
        {fourcc('h', 'h', 'e', 'a'), &hhea}, {fourcc('l', 'o', 'c', 'a'), &loca},
        {fourcc('g', 'l', 'y', 'f'), &glyf}, {fourcc('c', 'm', 'a', 'p'), &cmap},
    };
    for (uint64_t i = 0u; i < tables; ++i) {
        const uint8_t *rec = base + off + 12u + 16u * i;
        const uint32_t tag = rd32(rec);
        const uint64_t tOff = rd32(rec + 8);
        const uint64_t tLen = rd32(rec + 12);
        if (tOff > size || tLen > size - tOff)
            return false;
        if (tag == fourcc('C', 'F', 'F', ' '))
            return false; // CFF outlines are not supported
        for (const auto &w : wanted) {
            if (tag != w.tag)
                continue;
            if (w.span->found)
                return false; // duplicate table: stb would read the first
            w.span->off = tOff;
            w.span->len = tLen;
            w.span->found = true;
        }
    }
    for (const auto &w : wanted)
        if (!w.span->found)
            return false;

    if (head.len < 54u)
        return false;
    if (rd16(base + head.off + 18u) == 0u)
        return false; // unitsPerEm
    const uint32_t locFormat = rd16(base + head.off + 50u);
    if (locFormat > 1u)
        return false;

    if (maxp.len < 6u)
        return false;
    const uint64_t glyphs = rd16(base + maxp.off + 4u);
    if (glyphs == 0u)
        return false;
    if (hhea.len < 36u)
        return false;

    const uint64_t entry = locFormat ? 4u : 2u;
    if (loca.len < (glyphs + 1u) * entry)
        return false;
    auto locAt = [&](uint64_t i) -> uint64_t {
        const uint8_t *p = base + loca.off + i * entry;
        return locFormat ? uint64_t(rd32(p)) : 2u * uint64_t(rd16(p));
    };
    uint64_t prev = locAt(0u);
    for (uint64_t g = 0u; g < glyphs; ++g) {
        const uint64_t next = locAt(g + 1u);
        if (next < prev || next > glyf.len)
            return false;
        // stb reads a glyph's 10-byte header whenever the glyph is not empty.
        if (next > prev && next - prev < 10u)
            return false;
        prev = next;
    }

    if (!validateCmap(base + cmap.off, cmap.len))
        return false;
    numGlyphs = static_cast<int>(glyphs);
    return true;
}

// Offset of the sfnt to open: 0, or the first font of a TTC. -1 if the bytes
// are not a usable TrueType font.
int64_t validFontOffset(std::span<const uint8_t> b, int &numGlyphs) {
    if (b.size() < 12u)
        return -1;
    uint64_t off = 0u;
    if (rd32(b.data()) == fourcc('t', 't', 'c', 'f')) {
        const uint64_t fonts = rd32(b.data() + 8);
        if (fonts == 0u || 12u + 4u * fonts > b.size())
            return -1;
        off = rd32(b.data() + 12);
    }
    if (off > static_cast<uint64_t>(std::numeric_limits<int>::max()))
        return -1;
    return validateSfnt(b, off, numGlyphs) ? static_cast<int64_t>(off) : -1;
}

struct Face {
    stbtt_fontinfo info{};
    bool ok = false;
    int numGlyphs = 0;
    double unit = 0.0; // pixels per font unit at one em
};

void openFace(Face &face, std::span<const uint8_t> bytes) {
    face.ok = false;
    if (bytes.empty())
        return;
    const int64_t offset = validFontOffset(bytes, face.numGlyphs);
    if (offset < 0)
        return;
    if (!stbtt_InitFont(&face.info, bytes.data(), static_cast<int>(offset)))
        return;
    face.unit = stbtt_ScaleForMappingEmToPixels(&face.info, 1.0f);
    face.ok = face.unit > 0.0;
}

struct Box {
    int x0 = 0;
    int y0 = 0;
    int x1 = 0;
    int y1 = 0;
};

Box naturalBox(const Face &face, int glyph) {
    Box b;
    stbtt_GetGlyphBox(&face.info, glyph, &b.x0, &b.y0, &b.x1, &b.y1);
    return b;
}

// Glyph index of a codepoint with a drawable outline, or 0.
int drawableGlyph(const Face &face, char32_t cp) {
    if (!face.ok || cp == 0u)
        return 0;
    const int glyph = stbtt_FindGlyphIndex(&face.info, static_cast<int>(cp));
    if (glyph <= 0 || glyph >= face.numGlyphs)
        return 0;
    const Box b = naturalBox(face, glyph);
    return (b.x1 > b.x0 && b.y1 > b.y0) ? glyph : 0;
}

// A font the renderer can use: it opens, and A, a and 0 each have an outline.
bool usableFont(std::span<const uint8_t> bytes) {
    Face face;
    openFace(face, bytes);
    return face.ok && drawableGlyph(face, U'A') != 0 &&
           drawableGlyph(face, U'a') != 0 && drawableGlyph(face, U'0') != 0;
}

// Letters and digits: A-Z, a-z, 0-9, U+00C0 to U+00FF except the multiply and
// divide signs, and U+0152 and U+0153.
bool isLetterOrDigit(char32_t cp) {
    if ((cp >= U'0' && cp <= U'9') || (cp >= U'A' && cp <= U'Z') ||
        (cp >= U'a' && cp <= U'z'))
        return true;
    if (cp >= U'\u00C0' && cp <= U'\u00FF')
        return cp != U'\u00D7' && cp != U'\u00F7';
    return cp == U'\u0152' || cp == U'\u0153';
}

// The width cap of one face: kWidthCap times the median of target width over
// natural width, for the letters and digits that this face draws in the
// region. Without such a sample the face has no cap.
double widthCap(const Face &face, const std::array<Target, kCells> &target,
                const std::array<bool, kCells> &has) {
    std::vector<double> ratios;
    for (uint32_t row = 0u; row < kHdFontRows; ++row) {
        for (uint32_t col = 0u; col < kHdFontCols; ++col) {
            const size_t i = size_t(row) * kHdFontCols + col;
            const char32_t cp = kLayout[row][col];
            if (!has[i] || !isLetterOrDigit(cp))
                continue;
            const int glyph = drawableGlyph(face, cp);
            if (glyph == 0)
                continue;
            const Box b = naturalBox(face, glyph);
            const double natW = (b.x1 - b.x0) * face.unit;
            if (natW > 0.0)
                ratios.push_back((target[i].right - target[i].left) / natW);
        }
    }
    if (ratios.empty())
        return std::numeric_limits<double>::infinity();
    std::sort(ratios.begin(), ratios.end());
    const size_t mid = ratios.size() / 2u;
    const double median = ratios.size() % 2u == 1u
                              ? ratios[mid]
                              : (ratios[mid - 1u] + ratios[mid]) / 2.0;
    return kWidthCap * median;
}

// The cap a cell is drawn with: only letters and digits are capped.
double capFor(char32_t cp, double faceCap) {
    return isLetterOrDigit(cp) ? faceCap
                               : std::numeric_limits<double>::infinity();
}

// ---------------------------------------------------------------------------
// Output
// ---------------------------------------------------------------------------

// The four bytes of an output texel inside cell (col, row).
uint8_t *outTexel(std::vector<uint8_t> &rgba, uint32_t col, uint32_t row,
                  uint32_t x, uint32_t y) {
    const size_t index = (size_t(row) * kOutCellH + y) * kHdFontOutW +
                         size_t(col) * kOutCellW + x;
    return &rgba[index * 4u];
}

void setTexel(uint8_t *dst, Rgb colour, uint8_t alpha) {
    dst[0] = colour.r;
    dst[1] = colour.g;
    dst[2] = colour.b;
    dst[3] = alpha;
}

// Renders a glyph into its cell so its ink box is the target box times the
// scale, with any width the cap leaves over split evenly on both sides.
bool drawGlyph(const Face &face, int glyph, const Target &t, double cap,
               std::vector<uint8_t> &rgba, uint32_t col, uint32_t row,
               Rgb colour, uint8_t alphaMax) {
    const Box b = naturalBox(face, glyph);
    const double natW = (b.x1 - b.x0) * face.unit;
    const double natH = (b.y1 - b.y0) * face.unit;
    const double k = kHdFontScale;
    const double w = t.right - t.left;
    const double h = t.bottom - t.top;
    // Vertical: the height is the target height exactly.
    // Horizontal: capped, and the rest of the width is centred.
    const double sy = h / natH;
    const double sx = std::min(w / natW, cap);
    const float scaleX = static_cast<float>(sx * k * face.unit);
    const float scaleY = static_cast<float>(sy * k * face.unit);
    const double left = k * t.left + (k * w - k * sx * natW) / 2.0;
    const double top = k * t.top;
    const float shiftX = static_cast<float>(left - b.x0 * double(scaleX));
    // stb flips Y: the glyph's top edge lands at -y1 * scale + shift.
    const float shiftY = static_cast<float>(top + b.y1 * double(scaleY));

    int ix0 = 0;
    int iy0 = 0;
    int ix1 = 0;
    int iy1 = 0;
    stbtt_GetGlyphBitmapBoxSubpixel(&face.info, glyph, scaleX, scaleY, shiftX,
                                    shiftY, &ix0, &iy0, &ix1, &iy1);
    const int bw = ix1 - ix0;
    const int bh = iy1 - iy0;
    if (bw <= 0 || bh <= 0)
        return false;
    std::vector<uint8_t> cov(static_cast<size_t>(bw) * static_cast<size_t>(bh),
                             0u);
    stbtt_MakeGlyphBitmapSubpixel(&face.info, cov.data(), bw, bh, bw, scaleX,
                                  scaleY, shiftX, shiftY, glyph);

    const int frame = static_cast<int>(kHdFontScale * kFrame);
    const int outW = static_cast<int>(kOutCellW);
    const int outH = static_cast<int>(kOutCellH);
    for (int j = 0; j < bh; ++j) {
        const int y = iy0 + j;
        if (y < frame || y >= outH - frame)
            continue;
        for (int i = 0; i < bw; ++i) {
            const int x = ix0 + i;
            if (x < frame || x >= outW - frame)
                continue;
            const uint8_t c = cov[static_cast<size_t>(j) * bw + i];
            if (c == 0u)
                continue;
            const uint8_t alpha = static_cast<uint8_t>(
                (uint32_t(c) * alphaMax + 127u) / 255u);
            setTexel(outTexel(rgba, col, row, static_cast<uint32_t>(x),
                              static_cast<uint32_t>(y)),
                     colour, alpha);
        }
    }
    return true;
}

// The original cell, enlarged by nearest neighbour, inside the frame and moved
// right by shiftPx output texels (the same shift the glyphs get).
void copyCell(const std::vector<uint8_t> &index, const PaletteInfo &pal,
              std::vector<uint8_t> &rgba, uint32_t col, uint32_t row,
              Rgb colour, uint32_t shiftPx) {
    const uint32_t frame = kHdFontScale * static_cast<uint32_t>(kFrame);
    for (uint32_t y = frame; y < kOutCellH - frame; ++y) {
        for (uint32_t x = frame; x < kOutCellW - frame; ++x) {
            if (x < shiftPx)
                continue; // left of the copied cell: stays transparent
            const uint32_t sx = (x - shiftPx) / kHdFontScale;
            const uint32_t sy = y / kHdFontScale;
            const size_t src = size_t(row * kHdFontCellH + sy) * kHdFontRegionW +
                               size_t(col) * kHdFontCellW + sx;
            setTexel(outTexel(rgba, col, row, x, y), colour,
                     entryAlpha(pal, index[src]));
        }
    }
}

} // namespace

char32_t hdFontCellCodepoint(uint32_t col, uint32_t row) {
    if (col >= kHdFontCols || row >= kHdFontRows)
        return 0;
    return kLayout[row][col];
}

std::vector<HdFontInk> hdFontMeasureInk(const HdFontSource &source,
                                        const HdFontPalette &palette) {
    if (!regionFits(source))
        return {};
    const PaletteInfo pal = analysePalette(palette);
    const std::vector<float> cov =
        coveragePlane(decodeRegion(source), pal);
    std::vector<HdFontInk> out(kCells);
    for (uint32_t row = 0u; row < kHdFontRows; ++row) {
        for (uint32_t col = 0u; col < kHdFontCols; ++col) {
            const Ink ink = measureCell(cov, col, row);
            HdFontInk &o = out[size_t(row) * kHdFontCols + col];
            o.present = ink.present;
            o.left = static_cast<float>(ink.left);
            o.top = static_cast<float>(ink.top);
            o.right = static_cast<float>(ink.right);
            o.bottom = static_cast<float>(ink.bottom);
        }
    }
    return out;
}

HdFontResult hdFontUpscale(const HdFontSource &source,
                           const HdFontPalette &palette,
                           const HdFontFaces &faces) {
    HdFontResult result;
    if (!regionFits(source)) {
        result.status = HdFontStatus::BadSource;
        return result;
    }
    const PaletteInfo pal = analysePalette(palette);
    if (pal.multicolour) {
        result.status = HdFontStatus::PaletteMultiColour;
        return result;
    }

    const std::vector<uint8_t> index = decodeRegion(source);
    const std::vector<float> cov = coveragePlane(index, pal);

    Face primary;
    Face symbols;
    openFace(primary, faces.primary);
    openFace(symbols, faces.symbols);

    std::array<Target, kCells> target{};
    std::array<bool, kCells> has{};
    std::array<uint32_t, kCells> shiftPx{};
    for (uint32_t row = 0u; row < kHdFontRows; ++row) {
        for (uint32_t col = 0u; col < kHdFontCols; ++col) {
            const size_t i = size_t(row) * kHdFontCols + col;
            const Ink ink = measureCell(cov, col, row);
            if (!ink.present)
                continue;
            target[i] = clampToFrame(ink);
            has[i] = !target[i].empty();
            shiftPx[i] = static_cast<uint32_t>(
                frameShift(ink) * kHdFontScale + 0.5);
        }
    }
    // Each face is capped by the letters and digits it draws itself.
    const double primaryCap = widthCap(primary, target, has);
    const double symbolsCap = widthCap(symbols, target, has);

    const Rgb colour = pal.colour;
    result.width = kHdFontOutW;
    result.height = kHdFontOutH;
    result.rgba.assign(size_t(kHdFontOutW) * kHdFontOutH * 4u, 0u);
    for (size_t p = 0u; p < size_t(kHdFontOutW) * kHdFontOutH; ++p) {
        result.rgba[p * 4u + 0u] = colour.r;
        result.rgba[p * 4u + 1u] = colour.g;
        result.rgba[p * 4u + 2u] = colour.b;
    }

    result.cells.assign(kCells, HdFontCell{});
    for (uint32_t row = 0u; row < kHdFontRows; ++row) {
        for (uint32_t col = 0u; col < kHdFontCols; ++col) {
            const size_t i = size_t(row) * kHdFontCols + col;
            HdFontCell &cell = result.cells[i];
            cell.codepoint = kLayout[row][col];
            if (!has[i]) {
                cell.source = HdFontCellSource::Empty;
                continue;
            }
            const int glyph = drawableGlyph(primary, cell.codepoint);
            if (glyph != 0 &&
                drawGlyph(primary, glyph, target[i],
                          capFor(cell.codepoint, primaryCap), result.rgba, col,
                          row, colour, pal.alphaMax)) {
                cell.source = HdFontCellSource::Font;
                continue;
            }
            const int symbol = drawableGlyph(symbols, cell.codepoint);
            if (symbol != 0 &&
                drawGlyph(symbols, symbol, target[i],
                          capFor(cell.codepoint, symbolsCap), result.rgba, col,
                          row, colour, pal.alphaMax)) {
                cell.source = HdFontCellSource::Symbols;
                continue;
            }
            copyCell(index, pal, result.rgba, col, row, colour, shiftPx[i]);
            cell.source = HdFontCellSource::Copy;
        }
    }
    result.status = HdFontStatus::Ok;
    return result;
}

uint64_t hdFontRegionHash(const HdFontSource &source,
                          const HdFontPalette &palette) {
    if (!regionFits(source))
        return 0u;
    uint64_t h = 1469598103934665603ull;
    auto mix = [&h](uint8_t v) {
        h ^= v;
        h *= 1099511628211ull;
    };
    for (uint32_t y = 0u; y < kHdFontRegionH; ++y)
        for (uint32_t x = 0u; x < kHdFontRegionW; ++x)
            mix(texelIndex(source, x, y));
    for (const HdFontPaletteEntry &e : palette) {
        mix(e.r);
        mix(e.g);
        mix(e.b);
        mix(e.a);
    }
    return h;
}

bool hdFontUsable(std::span<const uint8_t> bytes) {
    return usableFont(bytes);
}

HdFontTextMask hdFontTextMask(std::span<const uint8_t> bytes,
                              std::u32string_view text, double left,
                              double top, double right, double bottom,
                              uint32_t outW, uint32_t outH) {
    constexpr uint32_t kMaxSide = 4096u;
    HdFontTextMask out;
    const double boxW = right - left;
    const double boxH = bottom - top;
    if (text.empty() || outW == 0u || outH == 0u || outW > kMaxSide ||
        outH > kMaxSide || !(boxW > 0.0) || !(boxH > 0.0))
        return out;
    Face face;
    openFace(face, bytes);
    if (!face.ok)
        return out;

    // Each drawn character with its pen position, in font units; the ink box
    // of the whole string in the same units.
    struct Slot {
        int glyph = 0;
        int pen = 0;
    };
    std::vector<Slot> slots;
    slots.reserve(text.size());
    int pen = 0;
    int xMin = std::numeric_limits<int>::max();
    int xMax = std::numeric_limits<int>::min();
    int yMin = std::numeric_limits<int>::max();
    int yMax = std::numeric_limits<int>::min();
    for (char32_t cp : text) {
        const int glyph = (cp == 0u || cp > 0x10FFFFu)
                              ? 0
                              : stbtt_FindGlyphIndex(&face.info,
                                                     static_cast<int>(cp));
        if (cp == U' ') {
            if (glyph <= 0 || glyph >= face.numGlyphs)
                return out;
            int advance = 0;
            int bearing = 0;
            stbtt_GetGlyphHMetrics(&face.info, glyph, &advance, &bearing);
            pen += advance;
            continue;
        }
        const int drawn = drawableGlyph(face, cp);
        if (drawn == 0)
            return out;
        int advance = 0;
        int bearing = 0;
        stbtt_GetGlyphHMetrics(&face.info, drawn, &advance, &bearing);
        const Box b = naturalBox(face, drawn);
        xMin = std::min(xMin, pen + b.x0);
        xMax = std::max(xMax, pen + b.x1);
        yMin = std::min(yMin, b.y0);
        yMax = std::max(yMax, b.y1);
        slots.push_back(Slot{drawn, pen});
        pen += advance;
    }
    if (slots.empty() || xMax <= xMin || yMax <= yMin)
        return out;

    // stb flips Y: the top of the ink, yMax, lands on `top`.
    const double scaleX = boxW / double(xMax - xMin);
    const double scaleY = boxH / double(yMax - yMin);
    const float sx = static_cast<float>(scaleX);
    const float sy = static_cast<float>(scaleY);
    const float shiftY = static_cast<float>(top + yMax * scaleY);

    out.ok = true;
    out.width = outW;
    out.height = outH;
    out.alpha.assign(size_t(outW) * outH, 0u);
    for (const Slot &s : slots) {
        const float shiftX =
            static_cast<float>(left + double(s.pen - xMin) * scaleX);
        int ix0 = 0;
        int iy0 = 0;
        int ix1 = 0;
        int iy1 = 0;
        stbtt_GetGlyphBitmapBoxSubpixel(&face.info, s.glyph, sx, sy, shiftX,
                                        shiftY, &ix0, &iy0, &ix1, &iy1);
        const int bw = ix1 - ix0;
        const int bh = iy1 - iy0;
        if (bw <= 0 || bh <= 0)
            continue;
        std::vector<uint8_t> cov(static_cast<size_t>(bw) * bh, 0u);
        stbtt_MakeGlyphBitmapSubpixel(&face.info, cov.data(), bw, bh, bw, sx,
                                      sy, shiftX, shiftY, s.glyph);
        for (int j = 0; j < bh; ++j) {
            const int y = iy0 + j;
            if (y < 0 || y >= int(outH))
                continue;
            for (int i = 0; i < bw; ++i) {
                const int x = ix0 + i;
                if (x < 0 || x >= int(outW))
                    continue;
                uint8_t &dst = out.alpha[size_t(y) * outW + size_t(x)];
                dst = std::max(dst, cov[static_cast<size_t>(j) * bw + i]);
            }
        }
    }
    return out;
}

std::vector<uint8_t> hdFontReadFile(const std::string &path) {
    std::vector<uint8_t> bytes;
    if (path.empty())
        return bytes;
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in)
        return bytes;
    const std::streamoff end = in.tellg();
    if (end <= 0 || static_cast<uint64_t>(end) > kMaxFontBytes)
        return bytes;
    bytes.resize(static_cast<size_t>(end));
    in.seekg(0, std::ios::beg);
    in.read(reinterpret_cast<char *>(bytes.data()),
            static_cast<std::streamsize>(end));
    if (in.gcount() != static_cast<std::streamsize>(end))
        bytes.clear();
    return bytes;
}

std::span<const uint8_t> hdFontBuiltinSerifBold() {
#if defined(DQ8_HD_EMBEDDED_FONTS)
    return {kHdFontSerifBoldData, kHdFontSerifBoldData_size};
#else
    return {};
#endif
}

std::span<const uint8_t> hdFontBuiltinSansBold() {
#if defined(DQ8_HD_EMBEDDED_FONTS)
    return {kHdFontSansBoldData, kHdFontSansBoldData_size};
#else
    return {};
#endif
}

HdFontFileSet hdFontLoadFiles() {
    HdFontFileSet set;
    const char *root = std::getenv("SystemRoot");
    const std::string fonts =
        std::string(root && *root ? root : "C:\\Windows") + "\\Fonts\\";

    // A file is kept only if it is a usable font; otherwise the caller moves on
    // to the next candidate.
    auto tryPrimary = [&set](const std::string &path) {
        std::vector<uint8_t> bytes = hdFontReadFile(path);
        if (!usableFont(bytes))
            return false;
        set.primary = std::move(bytes);
        set.primaryPath = path;
        return true;
    };

    const char *forced = std::getenv("DQ8_HD_FONT_FILE");
    if (forced && *forced) {
        tryPrimary(forced);
    } else {
        static constexpr const char *kPrimary[] = {
            "cambriab.ttf", "timesbd.ttf", "palab.ttf", "cambria.ttc",
            "times.ttf"};
        for (const char *name : kPrimary) {
            if (tryPrimary(fonts + name))
                break;
        }
    }
    std::vector<uint8_t> symbols = hdFontReadFile(fonts + "seguisym.ttf");
    if (usableFont(symbols))
        set.symbols = std::move(symbols);
    // Linux has no %SystemRoot%\Fonts. The bundled face stands in only when no
    // candidate served and the variable is unset: a bad forced file stays empty.
    if (set.primary.empty() && !(forced && *forced)) {
        const std::span<const uint8_t> builtin = hdFontBuiltinSerifBold();
        if (!builtin.empty() && usableFont(builtin)) {
            set.primary.assign(builtin.begin(), builtin.end());
            set.primaryPath = "<built-in>";
        }
    }
    return set;
}

} // namespace dq8::gfx
