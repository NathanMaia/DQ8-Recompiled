// gs_hd_font on a synthetic atlas, on Dear ImGui's Roboto (argv[1]) and on the
// two Liberation fonts (argv[2] serif, argv[3] sans). Covers measured ink boxes,
// glyph placement inside the box and the frame, the copy path for uncertain or
// missing characters, refused palettes, a TTC, the secondary font, index
// formats, region hashing, bad or missing fonts, the width caps, the frame
// shift, region origins, corrupt cmap tables, the loader's skipping of unusable
// files and its bundled fallback, and the symbols the bundled fonts lack. Also
// the HUD atlas (gs_hd_hud): cell tables, the set hash, measured boxes, the
// upscale, the text mask it uses, the HUD font loader, and the 256 x 512 titles
// atlas (sizes, cells, colour).

#include "gfx/gs/gs_hd_font.h"
#include "gfx/gs/gs_hd_hud.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <set>
#include <span>
#include <string>
#include <system_error>
#include <vector>

// setenv and unsetenv on POSIX, _putenv_s on Windows.
#include <stdlib.h>

namespace {

using dq8::gfx::HdFontCell;
using dq8::gfx::HdFontCellSource;
using dq8::gfx::HdFontFaces;
using dq8::gfx::HdFontInk;
using dq8::gfx::HdFontIndexFormat;
using dq8::gfx::HdFontPalette;
using dq8::gfx::HdFontResult;
using dq8::gfx::HdFontSource;
using dq8::gfx::HdFontStatus;

constexpr uint32_t kAtlasSize = 512u;
constexpr uint32_t kOutW = dq8::gfx::kHdFontOutW;
constexpr uint32_t kOutH = dq8::gfx::kHdFontOutH;
constexpr uint32_t kOutCellW = 88u;
constexpr uint32_t kOutCellH = 104u;
constexpr uint32_t kCols = dq8::gfx::kHdFontCols;
constexpr uint32_t kRows = dq8::gfx::kHdFontRows;

// Whether this build must have the Liberation fonts built in. It comes from the
// platform, not from what the library returns: a Linux build without them is a
// failure, and on Windows the built-in fonts are not compiled in at all.
#if defined(__linux__)
constexpr bool kBuiltinFontsExpected = true;
#else
constexpr bool kBuiltinFontsExpected = false;
#endif

int g_failures = 0;

void fail(const char *name, const char *what) {
    std::printf("FAIL: %s: %s\n", name, what);
    ++g_failures;
}

void expectNear(const char *name, const char *field, double actual,
                double expected, double tol = 1e-3) {
    if (std::fabs(actual - expected) > tol) {
        std::printf("FAIL: %s %s = %.4f, esperado %.4f\n", name, field, actual,
                    expected);
        ++g_failures;
    }
}

void expectEq(const char *name, const char *field, uint64_t actual,
              uint64_t expected) {
    if (actual != expected) {
        std::printf("FAIL: %s %s = %llu, esperado %llu\n", name, field,
                    static_cast<unsigned long long>(actual),
                    static_cast<unsigned long long>(expected));
        ++g_failures;
    }
}

// Sets or removes an environment variable for the loader's lookups. An empty
// value removes it, which the loaders treat as unset.
void setEnv(const char *name, const std::string &value) {
#if defined(_WIN32)
    _putenv_s(name, value.c_str());
#else
    if (value.empty())
        unsetenv(name);
    else
        setenv(name, value.c_str(), 1);
#endif
}

// Whether a font built into the binary is the same bytes as a file.
bool sameBytes(std::span<const uint8_t> a, const std::vector<uint8_t> &b) {
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin());
}

// ---------------------------------------------------------------------------
// Synthetic atlas: byte indices, one per texel, 512 wide.
// ---------------------------------------------------------------------------

size_t texel(uint32_t x, uint32_t y) {
    return static_cast<size_t>(y) * kAtlasSize + x;
}

// Fills texels [x0, x1) x [y0, y1) of cell (col, row) with an index.
void fillRect(std::vector<uint8_t> &atlas, uint32_t col, uint32_t row,
              uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1,
              uint8_t index) {
    for (uint32_t y = y0; y < y1; ++y)
        for (uint32_t x = x0; x < x1; ++x)
            atlas[texel(col * 22u + x, row * 26u + y)] = index;
}

// Palette 1 is opaque, 2 is half and 3 a quarter; all white. Entry 0 is clear.
HdFontPalette whitePalette() {
    HdFontPalette p{};
    for (auto &e : p) {
        e.r = e.g = e.b = 255u;
        e.a = 0u;
    }
    p[1].a = 0x80u;
    p[2].a = 0x40u;
    p[3].a = 0x20u;
    return p;
}

HdFontSource byteSource(const std::vector<uint8_t> &atlas) {
    HdFontSource s;
    s.atlas = std::span<const uint8_t>(atlas);
    s.atlasWidth = kAtlasSize;
    s.format = HdFontIndexFormat::Byte;
    return s;
}

// Every cell carries the same full-coverage box, [3, 18) x [5, 24).
std::vector<uint8_t> boxAtlas() {
    std::vector<uint8_t> atlas(size_t(kAtlasSize) * kAtlasSize, 0u);
    for (uint32_t row = 0; row < kRows; ++row)
        for (uint32_t col = 0; col < kCols; ++col)
            fillRect(atlas, col, row, 3u, 5u, 18u, 24u, 1u);
    return atlas;
}

// The 4x output texel at (x, y) of cell (col, row), alpha byte.
uint8_t outAlpha(const HdFontResult &r, uint32_t col, uint32_t row, uint32_t x,
                 uint32_t y) {
    const size_t index = (size_t(row) * kOutCellH + y) * kOutW +
                         size_t(col) * kOutCellW + x;
    return r.rgba[index * 4u + 3u];
}

uint8_t outRgb(const HdFontResult &r, uint32_t col, uint32_t row, uint32_t x,
               uint32_t y, uint32_t channel) {
    const size_t index = (size_t(row) * kOutCellH + y) * kOutW +
                         size_t(col) * kOutCellW + x;
    return r.rgba[index * 4u + channel];
}

size_t countSource(const HdFontResult &r, HdFontCellSource source) {
    size_t n = 0;
    for (const HdFontCell &c : r.cells)
        if (c.source == source)
            ++n;
    return n;
}

// The frame of 4 output texels around a cell must stay transparent.
bool frameIsEmpty(const HdFontResult &r, uint32_t col, uint32_t row) {
    for (uint32_t y = 0; y < kOutCellH; ++y)
        for (uint32_t x = 0; x < kOutCellW; ++x) {
            const bool inside = x >= 4u && x < kOutCellW - 4u && y >= 4u &&
                                y < kOutCellH - 4u;
            if (!inside && outAlpha(r, col, row, x, y) != 0u)
                return false;
        }
    return true;
}

// ---------------------------------------------------------------------------
// Cases
// ---------------------------------------------------------------------------

void testLayoutCodepoints() {
    const char *name = "layout";
    using dq8::gfx::hdFontCellCodepoint;
    expectEq(name, "(0,0) espaco", hdFontCellCodepoint(0, 0), 0x20u);
    expectEq(name, "(22,0) 7", hdFontCellCodepoint(22, 0), '7');
    expectEq(name, "(0,1) 8", hdFontCellCodepoint(0, 1), '8');
    expectEq(name, "(8,1) A", hdFontCellCodepoint(8, 1), 'A');
    expectEq(name, "(22,1) O", hdFontCellCodepoint(22, 1), 'O');
    expectEq(name, "(14,2) a", hdFontCellCodepoint(14, 2), 'a');
    expectEq(name, "(22,2) i", hdFontCellCodepoint(22, 2), 'i');
    expectEq(name, "(19,3) OE", hdFontCellCodepoint(19, 3), 0x152u);
    expectEq(name, "(20,3) em dash", hdFontCellCodepoint(20, 3), 0x2014u);
    expectEq(name, "(21,3) oe", hdFontCellCodepoint(21, 3), 0x153u);
    expectEq(name, "(22,3) uncertain", hdFontCellCodepoint(22, 3), 0u);
    expectEq(name, "(3,4) uncertain", hdFontCellCodepoint(3, 4), 0u);
    expectEq(name, "(4,4) guillemet", hdFontCellCodepoint(4, 4), 0xBBu);
    expectEq(name, "(5,4) inverted question", hdFontCellCodepoint(5, 4), 0xBFu);
    expectEq(name, "(6,4) A-grave", hdFontCellCodepoint(6, 4), 0xC0u);
    expectEq(name, "(22,4) O-circumflex", hdFontCellCodepoint(22, 4), 0xD4u);
    expectEq(name, "(5,6) uncertain", hdFontCellCodepoint(5, 6), 0u);
    expectEq(name, "(12,6) left arrow", hdFontCellCodepoint(12, 6), 0x2190u);
    expectEq(name, "(21,6) tilde", hdFontCellCodepoint(21, 6), '~');
    expectEq(name, "(22,6) music note", hdFontCellCodepoint(22, 6), 0x266Au);
    expectEq(name, "(0,5) O-umlaut", hdFontCellCodepoint(0, 5), 0xD6u);
    expectEq(name, "(14,7) o-tilde", hdFontCellCodepoint(14, 7), 0xF5u);
    expectEq(name, "(15,7) empty", hdFontCellCodepoint(15, 7), 0u);
    expectEq(name, "out of grid", hdFontCellCodepoint(23, 0), 0u);
    expectEq(name, "out of grid row", hdFontCellCodepoint(0, 8), 0u);
}

void testMeasureMatchesDrawnBoxes() {
    const char *name = "measure";
    std::vector<uint8_t> atlas(size_t(kAtlasSize) * kAtlasSize, 0u);
    // Cell (0,0): full texels only.
    fillRect(atlas, 0, 0, 3, 5, 10, 20, 1);
    // Cell (1,0): half-covered left column, quarter-covered right column.
    fillRect(atlas, 1, 0, 4, 5, 10, 20, 1);
    fillRect(atlas, 1, 0, 3, 5, 4, 20, 2);
    fillRect(atlas, 1, 0, 10, 5, 11, 20, 3);
    // Cell (2,0): half-covered top row, quarter-covered bottom row.
    fillRect(atlas, 2, 0, 4, 6, 10, 19, 1);
    fillRect(atlas, 2, 0, 4, 5, 10, 6, 2);
    fillRect(atlas, 2, 0, 4, 19, 10, 20, 3);

    const std::vector<HdFontInk> ink =
        dq8::gfx::hdFontMeasureInk(byteSource(atlas), whitePalette());
    expectEq(name, "count", ink.size(), kCols * kRows);
    if (ink.size() != kCols * kRows)
        return;

    const HdFontInk &a = ink[0];
    if (!a.present)
        fail(name, "cell 0 not present");
    expectNear(name, "c0.left", a.left, 3.0);
    expectNear(name, "c0.top", a.top, 5.0);
    expectNear(name, "c0.right", a.right, 10.0);
    expectNear(name, "c0.bottom", a.bottom, 20.0);
    const HdFontInk &b = ink[1];
    if (!b.present)
        fail(name, "cell 1 not present");
    expectNear(name, "c1.left", b.left, 3.5);
    expectNear(name, "c1.top", b.top, 5.0);
    expectNear(name, "c1.right", b.right, 10.25);
    expectNear(name, "c1.bottom", b.bottom, 20.0);
    const HdFontInk &c = ink[2];
    if (!c.present)
        fail(name, "cell 2 not present");
    expectNear(name, "c2.left", c.left, 4.0);
    expectNear(name, "c2.top", c.top, 5.5);
    expectNear(name, "c2.right", c.right, 10.0);
    expectNear(name, "c2.bottom", c.bottom, 19.25);
    if (ink[kCols].present)
        fail(name, "empty cell reported as present");
}

void testInkInsideBoxAndFrame(const std::vector<uint8_t> &roboto) {
    const char *name = "box";
    const std::vector<uint8_t> atlas = boxAtlas();
    const HdFontResult r = dq8::gfx::hdFontUpscale(
        byteSource(atlas), whitePalette(), HdFontFaces{roboto, {}});
    expectEq(name, "status", static_cast<uint64_t>(r.status),
             static_cast<uint64_t>(HdFontStatus::Ok));
    if (r.status != HdFontStatus::Ok)
        return;
    expectEq(name, "width", r.width, kOutW);
    expectEq(name, "height", r.height, kOutH);
    expectEq(name, "rgba bytes", r.rgba.size(),
             uint64_t(kOutW) * kOutH * 4u);
    expectEq(name, "cells", r.cells.size(), kCols * kRows);

    const size_t fonts = countSource(r, HdFontCellSource::Font);
    if (fonts < 100u)
        fail(name, "too few cells drawn from the font");

    for (uint32_t row = 0; row < kRows; ++row) {
        for (uint32_t col = 0; col < kCols; ++col) {
            if (!frameIsEmpty(r, col, row))
                fail(name, "frame texel is not transparent");
            const HdFontCell &cell = r.cells[row * kCols + col];
            if (cell.source != HdFontCellSource::Font)
                continue;

            // Box x4 is [12, 72) x [20, 96). Edge pixels may spill by one.
            int minX = 1 << 20, maxX = -1, minY = 1 << 20, maxY = -1;
            uint8_t peak = 0;
            for (int y = 0; y < int(kOutCellH); ++y)
                for (int x = 0; x < int(kOutCellW); ++x) {
                    const uint8_t a = outAlpha(r, col, row, x, y);
                    if (a == 0u)
                        continue;
                    if (outRgb(r, col, row, x, y, 0) != 255u)
                        fail(name, "ink colour is not the palette colour");
                    peak = a > peak ? a : peak;
                    minX = x < minX ? x : minX;
                    maxX = x > maxX ? x : maxX;
                    minY = y < minY ? y : minY;
                    maxY = y > maxY ? y : maxY;
                }
            if (maxX < 0) {
                fail(name, "font cell has no ink");
                continue;
            }
            if (minX < 11 || maxX > 72 || minY < 19 || maxY > 96)
                fail(name, "ink leaves the box x4");
            if (minY > 21 || maxY < 94)
                fail(name, "ink does not reach the box top and bottom");
            if (peak != 0x80u)
                fail(name, "fully covered texel is not alpha 0x80");
        }
    }
}

void testCopyKeepsOriginal() {
    const char *name = "copy";
    std::vector<uint8_t> atlas(size_t(kAtlasSize) * kAtlasSize, 0u);
    // Cell (5,6) is an uncertain slot in the layout (0), so it is copied.
    fillRect(atlas, 5, 6, 2, 3, 12, 20, 2);
    fillRect(atlas, 5, 6, 5, 8, 9, 12, 1);
    // Cell (0,7) is the musical note, which Roboto does not have.
    fillRect(atlas, 0, 7, 3, 3, 15, 20, 1);

    const HdFontResult r = dq8::gfx::hdFontUpscale(
        byteSource(atlas), whitePalette(), HdFontFaces{{}, {}});
    expectEq(name, "status", static_cast<uint64_t>(r.status),
             static_cast<uint64_t>(HdFontStatus::Ok));
    const HdFontCell &uncertain = r.cells[6 * kCols + 5];
    expectEq(name, "uncertain source", static_cast<uint64_t>(uncertain.source),
             static_cast<uint64_t>(HdFontCellSource::Copy));
    expectEq(name, "uncertain codepoint", uncertain.codepoint, 0u);

    // The enlarged copy: every texel of the inner 80 x 96 area takes the
    // alpha of the original texel under it.
    for (uint32_t y = 4; y < kOutCellH - 4u; ++y)
        for (uint32_t x = 4; x < kOutCellW - 4u; ++x) {
            const uint8_t idx = atlas[texel(5 * 22u + x / 4u, 6 * 26u + y / 4u)];
            const uint8_t want = idx == 2u ? 0x40u : idx == 1u ? 0x80u : 0u;
            if (outAlpha(r, 5, 6, x, y) != want) {
                fail(name, "copied cell does not match the original");
                return;
            }
        }
    if (!frameIsEmpty(r, 5, 6))
        fail(name, "copied cell frame is not transparent");

    const HdFontCell &note = r.cells[7 * kCols + 0];
    expectEq(name, "note codepoint", note.codepoint, 0x266Bu);
    expectEq(name, "note source", static_cast<uint64_t>(note.source),
             static_cast<uint64_t>(HdFontCellSource::Copy));
}

void testPaletteMultiColourRefused() {
    const char *name = "palette";
    std::vector<uint8_t> atlas = boxAtlas();
    HdFontPalette p = whitePalette();
    p[2].r = 255u;
    p[2].g = 0u;
    p[2].b = 0u; // visible, red: not the same colour as entry 1
    const HdFontResult r = dq8::gfx::hdFontUpscale(byteSource(atlas), p,
                                                   HdFontFaces{{}, {}});
    expectEq(name, "refused status", static_cast<uint64_t>(r.status),
             static_cast<uint64_t>(HdFontStatus::PaletteMultiColour));
    expectEq(name, "refused rgba", r.rgba.size(), 0u);
    expectEq(name, "refused cells", r.cells.size(), 0u);

    // A hidden entry may differ in colour: it is not visible, so it is fine.
    HdFontPalette hidden = whitePalette();
    hidden[5].r = 0u;
    hidden[5].b = 255u;
    const HdFontResult ok = dq8::gfx::hdFontUpscale(byteSource(atlas), hidden,
                                                    HdFontFaces{{}, {}});
    expectEq(name, "hidden entry status", static_cast<uint64_t>(ok.status),
             static_cast<uint64_t>(HdFontStatus::Ok));
}

void testBadSourceRefused() {
    const char *name = "source";
    std::vector<uint8_t> small(100u, 0u);
    const HdFontResult r = dq8::gfx::hdFontUpscale(
        byteSource(small), whitePalette(), HdFontFaces{{}, {}});
    expectEq(name, "short atlas status", static_cast<uint64_t>(r.status),
             static_cast<uint64_t>(HdFontStatus::BadSource));
    expectEq(name, "short atlas measure",
             dq8::gfx::hdFontMeasureInk(byteSource(small), whitePalette()).size(),
             0u);
    expectEq(name, "short atlas hash",
             dq8::gfx::hdFontRegionHash(byteSource(small), whitePalette()), 0u);
}

void testTtcMatchesTtf(const std::vector<uint8_t> &roboto) {
    const char *name = "ttc";
    // Wrap the TrueType file in a one-font TTC. Table offsets are absolute,
    // so each one moves by the 16-byte header.
    std::vector<uint8_t> ttc = {'t', 't', 'c', 'f', 0x00, 0x01, 0x00, 0x00,
                                0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x10};
    ttc.insert(ttc.end(), roboto.begin(), roboto.end());
    const uint32_t tables = (uint32_t(roboto[4]) << 8) | roboto[5];
    for (uint32_t i = 0; i < tables; ++i) {
        const size_t at = 16u + 12u + 16u * i + 8u;
        uint32_t off = (uint32_t(ttc[at]) << 24) | (uint32_t(ttc[at + 1]) << 16) |
                       (uint32_t(ttc[at + 2]) << 8) | ttc[at + 3];
        off += 16u;
        ttc[at] = static_cast<uint8_t>(off >> 24);
        ttc[at + 1] = static_cast<uint8_t>(off >> 16);
        ttc[at + 2] = static_cast<uint8_t>(off >> 8);
        ttc[at + 3] = static_cast<uint8_t>(off);
    }

    const std::vector<uint8_t> atlas = boxAtlas();
    const HdFontResult plain = dq8::gfx::hdFontUpscale(
        byteSource(atlas), whitePalette(), HdFontFaces{roboto, {}});
    const HdFontResult wrapped = dq8::gfx::hdFontUpscale(
        byteSource(atlas), whitePalette(), HdFontFaces{ttc, {}});
    expectEq(name, "font cells", countSource(wrapped, HdFontCellSource::Font),
             countSource(plain, HdFontCellSource::Font));
    if (plain.rgba != wrapped.rgba)
        fail(name, "TTC index 0 renders differently from the TTF");
}

void testBadFontsDoNotCrash(const std::vector<uint8_t> &roboto) {
    const char *name = "bad fonts";
    const std::vector<uint8_t> atlas = boxAtlas();
    const HdFontPalette pal = whitePalette();

    // Missing: every cell is copied or empty.
    const HdFontResult none =
        dq8::gfx::hdFontUpscale(byteSource(atlas), pal, HdFontFaces{{}, {}});
    expectEq(name, "missing status", static_cast<uint64_t>(none.status),
             static_cast<uint64_t>(HdFontStatus::Ok));
    expectEq(name, "missing font cells",
             countSource(none, HdFontCellSource::Font), 0u);

    // Garbage bytes.
    std::vector<uint8_t> garbage(4096u);
    uint32_t seed = 12345u;
    for (uint8_t &b : garbage) {
        seed = seed * 1664525u + 1013904223u;
        b = static_cast<uint8_t>(seed >> 24);
    }
    const HdFontResult g =
        dq8::gfx::hdFontUpscale(byteSource(atlas), pal, HdFontFaces{garbage, {}});
    expectEq(name, "garbage font cells", countSource(g, HdFontCellSource::Font),
             0u);

    // Truncated: the directory points past the end.
    const std::vector<uint8_t> cut(roboto.begin(), roboto.begin() + 1000);
    const HdFontResult t =
        dq8::gfx::hdFontUpscale(byteSource(atlas), pal, HdFontFaces{cut, {}});
    expectEq(name, "truncated font cells", countSource(t, HdFontCellSource::Font),
             0u);

    // CFF-flavoured tag.
    std::vector<uint8_t> otto = roboto;
    otto[0] = 'O';
    otto[1] = 'T';
    otto[2] = 'T';
    otto[3] = 'O';
    const HdFontResult o =
        dq8::gfx::hdFontUpscale(byteSource(atlas), pal, HdFontFaces{otto, {}});
    expectEq(name, "OTTO font cells", countSource(o, HdFontCellSource::Font), 0u);

    // A glyph table that points past the end of the file.
    std::vector<uint8_t> bad = roboto;
    const uint32_t tables = (uint32_t(bad[4]) << 8) | bad[5];
    for (uint32_t i = 0; i < tables; ++i) {
        const size_t at = 12u + 16u * i;
        if (bad[at] == 'g' && bad[at + 1] == 'l' && bad[at + 2] == 'y' &&
            bad[at + 3] == 'f') {
            bad[at + 8] = 0x7fu;
            bad[at + 9] = 0xffu;
            bad[at + 10] = 0xffu;
            bad[at + 11] = 0xffu;
        }
    }
    const HdFontResult b =
        dq8::gfx::hdFontUpscale(byteSource(atlas), pal, HdFontFaces{bad, {}});
    expectEq(name, "glyf past end font cells",
             countSource(b, HdFontCellSource::Font), 0u);

    // A TTC whose only font lies beyond the file.
    std::vector<uint8_t> ttc = {'t', 't', 'c', 'f', 0x00, 0x01, 0x00, 0x00,
                                0x00, 0x00, 0x00, 0x01, 0x7f, 0xff, 0xff, 0xff};
    const HdFontResult c =
        dq8::gfx::hdFontUpscale(byteSource(atlas), pal, HdFontFaces{ttc, {}});
    expectEq(name, "TTC past end font cells",
             countSource(c, HdFontCellSource::Font), 0u);

    // The secondary font alone draws the glyphs.
    const HdFontResult sym =
        dq8::gfx::hdFontUpscale(byteSource(atlas), pal, HdFontFaces{{}, roboto});
    expectEq(name, "symbols-only font cells",
             countSource(sym, HdFontCellSource::Font), 0u);
    if (countSource(sym, HdFontCellSource::Symbols) == 0u)
        fail(name, "secondary font was not used");
}

void testNibbleMatchesByte(const std::vector<uint8_t> &roboto) {
    const char *name = "nibble";
    std::vector<uint8_t> bytes = boxAtlas();
    std::vector<uint8_t> packed(size_t(kAtlasSize / 2u) * kAtlasSize, 0u);
    for (uint32_t y = 0; y < kAtlasSize; ++y)
        for (uint32_t x = 0; x < kAtlasSize; ++x) {
            const uint8_t v = bytes[texel(x, y)] & 0x0Fu;
            uint8_t &dst = packed[size_t(y) * (kAtlasSize / 2u) + x / 2u];
            dst = (x & 1u) ? static_cast<uint8_t>((dst & 0x0Fu) | (v << 4))
                           : static_cast<uint8_t>((dst & 0xF0u) | v);
        }
    HdFontSource nib;
    nib.atlas = std::span<const uint8_t>(packed);
    nib.atlasWidth = kAtlasSize;
    nib.format = HdFontIndexFormat::Nibble;

    const HdFontPalette pal = whitePalette();
    const HdFontResult a = dq8::gfx::hdFontUpscale(byteSource(bytes), pal,
                                                   HdFontFaces{roboto, {}});
    const HdFontResult b =
        dq8::gfx::hdFontUpscale(nib, pal, HdFontFaces{roboto, {}});
    if (a.rgba != b.rgba)
        fail(name, "nibble output differs from byte output");
    expectEq(name, "hash same",
             dq8::gfx::hdFontRegionHash(byteSource(bytes), pal),
             dq8::gfx::hdFontRegionHash(nib, pal));
}

void testRegionHash() {
    const char *name = "hash";
    std::vector<uint8_t> atlas = boxAtlas();
    const HdFontPalette pal = whitePalette();
    const uint64_t base = dq8::gfx::hdFontRegionHash(byteSource(atlas), pal);
    if (base == 0u)
        fail(name, "valid region hashed to zero");

    const uint8_t kept = atlas[texel(40, 30)];
    atlas[texel(40, 30)] = 2u; // one texel of the region changes
    if (dq8::gfx::hdFontRegionHash(byteSource(atlas), pal) == base)
        fail(name, "texel change did not change the hash");
    atlas[texel(40, 30)] = kept;

    HdFontPalette other = pal;
    other[2].a = 0x41u;
    if (dq8::gfx::hdFontRegionHash(byteSource(atlas), other) == base)
        fail(name, "palette change did not change the hash");

    // The same region at another origin of a larger atlas hashes the same.
    std::vector<uint8_t> wide(size_t(kAtlasSize) * 2u * kAtlasSize, 0u);
    HdFontSource moved;
    moved.atlas = std::span<const uint8_t>(wide);
    moved.atlasWidth = kAtlasSize * 2u;
    moved.originX = 0u;
    moved.originY = 0u;
    for (uint32_t y = 0; y < kAtlasSize; ++y)
        for (uint32_t x = 0; x < kAtlasSize; ++x)
            wide[size_t(y) * kAtlasSize * 2u + x] = atlas[texel(x, y)];
    if (dq8::gfx::hdFontRegionHash(moved, pal) != base)
        fail(name, "same texels in a wider atlas hashed differently");
}

void testLoaderHandlesMissing() {
    const char *name = "loader";
    expectEq(name, "empty path", dq8::gfx::hdFontReadFile("").size(), 0u);
    expectEq(name, "missing file",
             dq8::gfx::hdFontReadFile("Z:/no/such/hd_font_missing.ttf").size(),
             0u);
    // Whatever this machine has; the call itself must not fail.
    const dq8::gfx::HdFontFileSet set = dq8::gfx::hdFontLoadFiles();
    std::printf("hd-font: primary %s, symbols %s\n",
                set.primary.empty() ? "none" : "found",
                set.symbols.empty() ? "none" : "found");
}

// Symbols the game may draw that the Liberation fonts might lack. A character
// without an outline keeps the game's original art, so these are listed, not
// failed.
constexpr char32_t kListedSymbols[] = {
    U'\u2190', U'\u2191', U'\u2192', U'\u2193', // arrows
    U'\u21D2',                                  // rightwards double arrow
    U'\u266A', U'\u266B',                       // eighth and beamed notes
    U'\u25CB', U'\u25CF',                       // white and black circles
    U'\u25B2', U'\u25BC',                       // up and down triangles
    U'\u25A1', U'\u25A0',                       // white and black squares
    U'\u2606', U'\u2605',                       // white and black stars
    U'\u203B',                                  // reference mark
    U'\u25B3', U'\u25BD',                       // white up and down triangles
};

void listMissingSymbols(const char *font, const std::vector<uint8_t> &bytes) {
    std::string missing;
    for (char32_t cp : kListedSymbols) {
        const dq8::gfx::HdFontTextMask m = dq8::gfx::hdFontTextMask(
            bytes, std::u32string(1, cp), 0.0, 0.0, 10.0, 10.0, 16u, 16u);
        if (!m.ok) {
            char code[16];
            std::snprintf(code, sizeof code, " U+%04X", static_cast<unsigned>(cp));
            missing += code;
        }
    }
    std::printf("bundled fonts: %s has no outline for:%s\n", font,
                missing.empty() ? " none" : missing.c_str());
}

// The two Liberation fonts, given as arguments on every platform. Each must be
// usable, and the copies built into a Linux binary must be the same files.
void testBundledFonts(const std::vector<uint8_t> &serif,
                      const std::vector<uint8_t> &sans) {
    const char *name = "bundled fonts";
    if (!dq8::gfx::hdFontUsable(serif))
        fail(name, "LiberationSerif-Bold.ttf not usable");
    if (!dq8::gfx::hdFontUsable(sans))
        fail(name, "LiberationSans-Bold.ttf not usable");
    const std::span<const uint8_t> builtinSerif =
        dq8::gfx::hdFontBuiltinSerifBold();
    const std::span<const uint8_t> builtinSans =
        dq8::gfx::hdFontBuiltinSansBold();
    if (kBuiltinFontsExpected && (builtinSerif.empty() || builtinSans.empty()))
        fail(name, "Linux build without the built-in fonts");
    if (!builtinSerif.empty() && !sameBytes(builtinSerif, serif))
        fail(name, "built-in serif differs from LiberationSerif-Bold.ttf");
    if (!builtinSans.empty() && !sameBytes(builtinSans, sans))
        fail(name, "built-in sans differs from LiberationSans-Bold.ttf");
    std::printf("bundled fonts: built-in %s\n",
                builtinSerif.empty() ? "not compiled in" : "compiled in, same files");
    listMissingSymbols("LiberationSerif-Bold.ttf", serif);
    listMissingSymbols("LiberationSans-Bold.ttf", sans);
}

// Output columns with ink (alpha > 0) in cell (col, row), counted as a width.
int inkWidth(const HdFontResult &r, uint32_t col, uint32_t row) {
    int lo = static_cast<int>(kOutCellW);
    int hi = -1;
    for (uint32_t y = 0; y < kOutCellH; ++y)
        for (uint32_t x = 0; x < kOutCellW; ++x)
            if (outAlpha(r, col, row, x, y) != 0u) {
                lo = std::min(lo, static_cast<int>(x));
                hi = std::max(hi, static_cast<int>(x));
            }
    return hi < 0 ? 0 : hi - lo + 1;
}

void expectWidthIn(const char *name, const char *what, int width, int lo,
                   int hi) {
    if (width < lo || width > hi) {
        std::printf("FAIL: %s %s width = %d, esperado entre %d e %d\n", name,
                    what, width, lo, hi);
        ++g_failures;
    }
}

// The box of boxAtlas is 15 texels, 60 output texels wide.
void testGlyphWidths(const std::vector<uint8_t> &roboto) {
    const char *name = "widths";
    const HdFontResult r = dq8::gfx::hdFontUpscale(
        byteSource(boxAtlas()), whitePalette(), HdFontFaces{roboto, {}});
    expectEq(name, "status", static_cast<uint64_t>(r.status),
             static_cast<uint64_t>(HdFontStatus::Ok));
    if (r.status != HdFontStatus::Ok)
        return;
    // Only letters and digits are capped, so punctuation fills the box.
    expectWidthIn(name, "-", inkWidth(r, 12, 0), 58, 62);
    expectWidthIn(name, ".", inkWidth(r, 13, 0), 58, 62);
    // M is wider than the median letter, so the cap does not reach it.
    expectWidthIn(name, "M", inkWidth(r, 20, 1), 58, 62);
    // I and i-grave are narrower than the median letter: the cap holds them
    // inside the box, short of the full 60 (measured 20 and 36 here).
    expectWidthIn(name, "I", inkWidth(r, 16, 1), 15, 48);
    expectWidthIn(name, "i-grave", inkWidth(r, 15, 5), 15, 48);
}

void clearCell(std::vector<uint8_t> &atlas, uint32_t col, uint32_t row) {
    fillRect(atlas, col, row, 0u, 0u, 22u, 26u, 0u);
}

void testFrameBorders(const std::vector<uint8_t> &roboto) {
    const char *name = "frame";
    std::vector<uint8_t> atlas = boxAtlas();
    // Cell (8,1), an A, with ink over the whole cell: [0,22) x [0,26).
    clearCell(atlas, 8, 1);
    fillRect(atlas, 8, 1, 0u, 0u, 22u, 26u, 1u);
    // Cell (5,6) is an uncertain slot, so it is copied. Only column 0 has ink
    // (rows 3 to 19), so there is room and the copy moves right one texel.
    clearCell(atlas, 5, 6);
    fillRect(atlas, 5, 6, 0u, 3u, 1u, 20u, 1u);
    // Cell (6,6) is copied with ink from column 0 to column 21: no room, so
    // nothing moves and column 0 is cut as before.
    clearCell(atlas, 6, 6);
    fillRect(atlas, 6, 6, 0u, 0u, 1u, 26u, 1u);
    fillRect(atlas, 6, 6, 1u, 0u, 22u, 26u, 2u);

    const HdFontResult r = dq8::gfx::hdFontUpscale(
        byteSource(atlas), whitePalette(), HdFontFaces{roboto, {}});
    expectEq(name, "status", static_cast<uint64_t>(r.status),
             static_cast<uint64_t>(HdFontStatus::Ok));
    if (r.status != HdFontStatus::Ok)
        return;

    // The glyph fills [1,21) x [1,25) of its cell, so it is 80 output texels
    // wide and stays inside the frame.
    if (r.cells[1 * kCols + 8].source != HdFontCellSource::Font)
        fail(name, "A is not drawn from the font");
    if (!frameIsEmpty(r, 8, 1))
        fail(name, "A reaches the frame");
    expectWidthIn(name, "A", inkWidth(r, 8, 1), 78, 82);

    // Column 0 moves to output columns 4 to 7, for source rows 3 to 19 (output
    // rows 12 to 79). Nothing else is drawn.
    if (r.cells[6 * kCols + 5].source != HdFontCellSource::Copy)
        fail(name, "(5,6) is not copied");
    if (!frameIsEmpty(r, 5, 6))
        fail(name, "(5,6) copy reaches the frame");
    int badShift = 0;
    for (uint32_t y = 4; y < kOutCellH - 4u; ++y)
        for (uint32_t x = 4; x < kOutCellW - 4u; ++x) {
            const uint8_t want = (x < 8u && y >= 12u && y < 80u) ? 0x80u : 0u;
            if (outAlpha(r, 5, 6, x, y) != want)
                ++badShift;
        }
    if (badShift != 0) {
        std::printf("FAIL: %s column-0 copy: %d texels differ\n", name,
                    badShift);
        ++g_failures;
    }

    // No room: columns 1 to 21 are index 2 (alpha 0x40) and stay where they are.
    if (r.cells[6 * kCols + 6].source != HdFontCellSource::Copy)
        fail(name, "(6,6) is not copied");
    if (!frameIsEmpty(r, 6, 6))
        fail(name, "(6,6) copy reaches the frame");
    int badNoRoom = 0;
    for (uint32_t y = 4; y < kOutCellH - 4u; ++y)
        for (uint32_t x = 4; x < kOutCellW - 4u; ++x)
            if (outAlpha(r, 6, 6, x, y) != 0x40u)
                ++badNoRoom;
    if (badNoRoom != 0) {
        std::printf("FAIL: %s no-room copy: %d texels differ\n", name,
                    badNoRoom);
        ++g_failures;
    }
}

// Only the secondary font is available: its letters get the cap of their own
// face, so the output matches the same font used as primary.
void testSecondaryOnlyMatchesPrimary(const std::vector<uint8_t> &roboto) {
    const char *name = "secondary only";
    const std::vector<uint8_t> atlas = boxAtlas();
    const HdFontPalette pal = whitePalette();
    const HdFontResult primary = dq8::gfx::hdFontUpscale(
        byteSource(atlas), pal, HdFontFaces{roboto, {}});
    const HdFontResult symbols = dq8::gfx::hdFontUpscale(
        byteSource(atlas), pal, HdFontFaces{{}, roboto});
    expectEq(name, "primary status", static_cast<uint64_t>(primary.status),
             static_cast<uint64_t>(HdFontStatus::Ok));
    expectEq(name, "secondary status", static_cast<uint64_t>(symbols.status),
             static_cast<uint64_t>(HdFontStatus::Ok));
    expectEq(name, "font cells", countSource(symbols, HdFontCellSource::Font),
             0u);
    if (countSource(symbols, HdFontCellSource::Symbols) < 100u)
        fail(name, "too few cells drawn from the secondary font");
    if (primary.rgba != symbols.rgba)
        fail(name, "secondary-only output differs from primary-only");
}

// Big-endian fields of a TrueType file.
size_t be16(const std::vector<uint8_t> &f, size_t at) {
    return (size_t(f[at]) << 8) | f[at + 1];
}

size_t be32(const std::vector<uint8_t> &f, size_t at) {
    return (size_t(f[at]) << 24) | (size_t(f[at + 1]) << 16) |
           (size_t(f[at + 2]) << 8) | f[at + 3];
}

void put16(std::vector<uint8_t> &f, size_t at, uint32_t v) {
    f[at] = static_cast<uint8_t>(v >> 8);
    f[at + 1] = static_cast<uint8_t>(v);
}

// File offsets of the cmap subtables; empty when the font has no cmap.
std::vector<size_t> cmapSubtables(const std::vector<uint8_t> &f) {
    std::vector<size_t> subs;
    const size_t tables = be16(f, 4);
    for (size_t i = 0; i < tables; ++i) {
        const size_t rec = 12u + 16u * i;
        if (f[rec] != 'c' || f[rec + 1] != 'm' || f[rec + 2] != 'a' ||
            f[rec + 3] != 'p')
            continue;
        const size_t cmap = be32(f, rec + 8);
        const size_t n = be16(f, cmap + 2);
        for (size_t s = 0; s < n; ++s)
            subs.push_back(cmap + be32(f, cmap + 4u + 8u * s + 4u));
        break;
    }
    return subs;
}

// Damaged cmap subtables must get the whole font refused: no crash, no glyph.
void testCorruptCmapRefused(const std::vector<uint8_t> &roboto) {
    const char *name = "cmap";
    const std::vector<uint8_t> atlas = boxAtlas();
    const HdFontPalette pal = whitePalette();
    auto drawn = [&](const std::vector<uint8_t> &font) {
        const HdFontResult r = dq8::gfx::hdFontUpscale(
            byteSource(atlas), pal, HdFontFaces{font, {}});
        expectEq(name, "status", static_cast<uint64_t>(r.status),
                 static_cast<uint64_t>(HdFontStatus::Ok));
        return countSource(r, HdFontCellSource::Font);
    };

    const std::vector<size_t> subs = cmapSubtables(roboto);
    size_t format4 = 0;
    for (size_t s : subs)
        if (be16(roboto, s) == 4u)
            ++format4;
    if (format4 == 0u) {
        fail(name, "Roboto has no format 4 subtable");
        return;
    }
    if (drawn(roboto) < 100u)
        fail(name, "intact font is not drawn");

    std::vector<uint8_t> f = roboto;
    for (size_t s : subs)
        if (be16(roboto, s) == 4u)
            put16(f, s + 8u, 0xFFFFu);
    expectEq(name, "searchRange 0xFFFF font cells", drawn(f), 0u);

    f = roboto;
    for (size_t s : subs)
        if (be16(roboto, s) == 4u)
            put16(f, s + 6u, static_cast<uint32_t>(be16(roboto, s + 6u) | 1u));
    expectEq(name, "odd segCountX2 font cells", drawn(f), 0u);

    f = roboto;
    put16(f, subs[0], 0u);
    put16(f, subs[0] + 2u, 0xFFFFu);
    expectEq(name, "format 0 length 0xFFFF font cells", drawn(f), 0u);
}

void expectBadSource(const char *name, const char *what,
                     const HdFontSource &s, const HdFontPalette &pal) {
    const HdFontResult r =
        dq8::gfx::hdFontUpscale(s, pal, HdFontFaces{{}, {}});
    if (r.status != HdFontStatus::BadSource) {
        std::printf("FAIL: %s %s: status not BadSource\n", name, what);
        ++g_failures;
    }
    if (!dq8::gfx::hdFontMeasureInk(s, pal).empty()) {
        std::printf("FAIL: %s %s: measure not empty\n", name, what);
        ++g_failures;
    }
    if (dq8::gfx::hdFontRegionHash(s, pal) != 0u) {
        std::printf("FAIL: %s %s: hash not zero\n", name, what);
        ++g_failures;
    }
}

// The region at (37, 11) of a 1024-texel atlas renders as it does at the
// origin of a 512-texel one, in both index formats, and the limits hold.
void testOriginAndLimits(const std::vector<uint8_t> &roboto) {
    const char *name = "origin";
    const HdFontPalette pal = whitePalette();
    const HdFontFaces faces{roboto, {}};
    const std::vector<uint8_t> ref = boxAtlas();
    const HdFontResult want = dq8::gfx::hdFontUpscale(byteSource(ref), pal, faces);

    constexpr uint32_t kRegionW = dq8::gfx::kHdFontRegionW;
    constexpr uint32_t kRegionH = dq8::gfx::kHdFontRegionH;
    constexpr uint32_t kWide = 1024u;
    constexpr uint32_t kOx = 37u;
    constexpr uint32_t kOy = 11u;
    constexpr uint32_t kWideRows = kOy + kRegionH;
    std::vector<uint8_t> bytes(size_t(kWide) * kWideRows, 0u);
    std::vector<uint8_t> packed(size_t(kWide / 2u) * kWideRows, 0u);
    for (uint32_t y = 0; y < kRegionH; ++y)
        for (uint32_t x = 0; x < kRegionW; ++x) {
            const uint8_t v = ref[texel(x, y)];
            const uint32_t ax = kOx + x;
            const uint32_t ay = kOy + y;
            bytes[size_t(ay) * kWide + ax] = v;
            // An odd origin puts the first texel in a high nibble.
            uint8_t &dst = packed[size_t(ay) * (kWide / 2u) + ax / 2u];
            dst = (ax & 1u) ? static_cast<uint8_t>((dst & 0x0Fu) | (v << 4))
                            : static_cast<uint8_t>((dst & 0xF0u) | v);
        }
    HdFontSource b;
    b.atlas = std::span<const uint8_t>(bytes);
    b.atlasWidth = kWide;
    b.originX = kOx;
    b.originY = kOy;
    b.format = HdFontIndexFormat::Byte;
    HdFontSource n = b;
    n.atlas = std::span<const uint8_t>(packed);
    n.format = HdFontIndexFormat::Nibble;

    const HdFontResult rb = dq8::gfx::hdFontUpscale(b, pal, faces);
    const HdFontResult rn = dq8::gfx::hdFontUpscale(n, pal, faces);
    expectEq(name, "byte status", static_cast<uint64_t>(rb.status),
             static_cast<uint64_t>(HdFontStatus::Ok));
    expectEq(name, "nibble status", static_cast<uint64_t>(rn.status),
             static_cast<uint64_t>(HdFontStatus::Ok));
    if (rb.rgba != want.rgba)
        fail(name, "byte region at (37,11) differs from the origin");
    if (rn.rgba != want.rgba)
        fail(name, "nibble region at (37,11) differs from the origin");
    expectEq(name, "byte hash", dq8::gfx::hdFontRegionHash(b, pal),
             dq8::gfx::hdFontRegionHash(byteSource(ref), pal));
    expectEq(name, "nibble hash", dq8::gfx::hdFontRegionHash(n, pal),
             dq8::gfx::hdFontRegionHash(byteSource(ref), pal));

    // The last x origin that fits, then one past it; likewise for y.
    HdFontSource lastX = b;
    lastX.originX = kWide - kRegionW;
    expectEq(name, "last x status",
             static_cast<uint64_t>(
                 dq8::gfx::hdFontUpscale(lastX, pal, faces).status),
             static_cast<uint64_t>(HdFontStatus::Ok));
    HdFontSource pastX = b;
    pastX.originX = kWide - kRegionW + 1u;
    expectBadSource(name, "x past the atlas", pastX, pal);
    HdFontSource pastY = b;
    pastY.originY = kOy + 1u;
    expectBadSource(name, "y past the atlas", pastY, pal);
    HdFontSource oddNibble = n;
    oddNibble.atlasWidth = kWide - 1u;
    expectBadSource(name, "odd nibble width", oddNibble, pal);
}

// Font files named in SystemRoot: a junk cambriab.ttf is skipped for the next
// candidate. The lookup joins the paths with backslashes, which Linux does not
// read as separators, so that order runs on Windows only. On both platforms a
// forced file is the only candidate (a junk one gives no primary), and with
// nothing under SystemRoot Linux uses the bundled Liberation Serif Bold.
void testLoaderSkipsUnusable(const std::vector<uint8_t> &roboto,
                             const std::vector<uint8_t> &serif) {
    const char *name = "loader skip";
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / "dq8_hd_font_loader_test";
    const fs::path fonts = dir / "Fonts";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(fonts, ec);

    std::vector<uint8_t> junk(4096u);
    uint32_t seed = 4242u;
    for (uint8_t &b : junk) {
        seed = seed * 1664525u + 1013904223u;
        b = static_cast<uint8_t>(seed >> 24);
    }
    {
        std::ofstream(fonts / "cambriab.ttf", std::ios::binary)
            .write(reinterpret_cast<const char *>(junk.data()),
                   static_cast<std::streamsize>(junk.size()));
        std::ofstream(fonts / "timesbd.ttf", std::ios::binary)
            .write(reinterpret_cast<const char *>(roboto.data()),
                   static_cast<std::streamsize>(roboto.size()));
    }

    // Save the environment; an empty value removes a variable.
    const char *oldRoot = std::getenv("SystemRoot");
    const char *oldForced = std::getenv("DQ8_HD_FONT_FILE");
    const std::string savedRoot = oldRoot ? oldRoot : "";
    const std::string savedForced = oldForced ? oldForced : "";

#if defined(_WIN32)
    setEnv("SystemRoot", dir.string());
    setEnv("DQ8_HD_FONT_FILE", "");
    const dq8::gfx::HdFontFileSet set = dq8::gfx::hdFontLoadFiles();
    if (set.primaryPath.empty() ||
        fs::path(set.primaryPath).filename().string() != "timesbd.ttf")
        fail(name, "junk cambriab.ttf was not skipped for timesbd.ttf");
    expectEq(name, "primary bytes", set.primary.size(), roboto.size());
#else
    std::printf("loader skip: candidate order under SystemRoot is Windows only\n");
#endif

    // Nothing under SystemRoot. Windows has no primary; Linux uses the bundled
    // Liberation Serif Bold, which must be the file given as argument.
    setEnv("SystemRoot", (dir / "NoFonts").string());
    setEnv("DQ8_HD_FONT_FILE", "");
    const dq8::gfx::HdFontFileSet none = dq8::gfx::hdFontLoadFiles();
    const std::span<const uint8_t> bundled = dq8::gfx::hdFontBuiltinSerifBold();
    if (!kBuiltinFontsExpected) {
        expectEq(name, "no fonts, primary bytes", none.primary.size(), 0u);
    } else {
        if (none.primaryPath != "<built-in>")
            fail(name, "bundled serif not used when no system font serves");
        if (!sameBytes(bundled, serif))
            fail(name, "bundled serif differs from LiberationSerif-Bold.ttf");
    }
    expectEq(name, "no fonts, symbols absent", none.symbols.size(), 0u);

    // A forced file is the only candidate: a junk one gives no primary, with or
    // without the bundled font, so a bad DQ8_HD_FONT_FILE leaves the text empty.
    setEnv("DQ8_HD_FONT_FILE", (fonts / "cambriab.ttf").string());
    expectEq(name, "forced junk primary",
             dq8::gfx::hdFontLoadFiles().primary.size(), 0u);

    setEnv("DQ8_HD_FONT_FILE", (fonts / "timesbd.ttf").string());
    expectEq(name, "forced usable primary",
             dq8::gfx::hdFontLoadFiles().primary.size(), roboto.size());

    setEnv("DQ8_HD_FONT_FILE", savedForced);
    setEnv("SystemRoot", savedRoot);
    fs::remove_all(dir, ec);
}

// ---------------------------------------------------------------------------
// HUD atlas (gs_hd_hud): synthetic 256 x 256 atlases laid out on each set's
// declared cells, plus the text mask and the HUD font loader.
// ---------------------------------------------------------------------------

namespace hud = dq8::gfx;
using HudSet = hud::HdHudSet;
using Rgba = std::vector<uint8_t>;

constexpr uint32_t kHudAtlas = hud::kHdHudAtlasSize;
constexpr uint32_t kHudOut = hud::kHdHudOutSize;

// A blank atlas, 256 wide and the given height.
Rgba blankHudAtlas(uint32_t height = kHudAtlas) {
    return Rgba(size_t(kHudAtlas) * height * 4u, 0u);
}

// Byte offset of the RGBA texel (x, y).
size_t hudTexel(uint32_t x, uint32_t y) {
    return (size_t(y) * kHudAtlas + x) * 4u;
}

hud::HdHudSource hudSource(const Rgba &rgba, uint32_t height = kHudAtlas) {
    hud::HdHudSource s;
    s.rgba = std::span<const uint8_t>(rgba);
    s.height = height;
    return s;
}

bool rectsOverlap(const hud::HdHudRect &a, const hud::HdHudRect &b) {
    return a.x < b.x + b.w && b.x < a.x + a.w && a.y < b.y + b.h &&
           b.y < a.y + a.h;
}

hud::HdHudRect rectOfCell(const hud::HdHudCell &c) {
    return hud::HdHudRect{c.x, c.y, c.w, c.h};
}

// Texels [x0, x1) x [y0, y1) painted in colour c at alpha a.
void fillHud(Rgba &rgba, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1,
             hud::HdHudRgb c, uint8_t a = 127u) {
    for (uint32_t y = y0; y < y1; ++y)
        for (uint32_t x = x0; x < x1; ++x) {
            uint8_t *t = &rgba[hudTexel(x, y)];
            t[0] = c.r;
            t[1] = c.g;
            t[2] = c.b;
            t[3] = a;
        }
}

// Cell c in one colour, alpha min(col[i], row[j]) of the game's opaque level.
void paintCoverage(Rgba &rgba, const hud::HdHudCell &c, hud::HdHudRgb colour,
                   const std::vector<double> &col,
                   const std::vector<double> &row) {
    for (uint32_t j = 0; j < c.h; ++j)
        for (uint32_t i = 0; i < c.w; ++i) {
            const double cov = std::min(col[i], row[j]);
            const long a = std::lround(cov * double(hud::kHdHudAlphaOpaqueIn));
            if (a <= 0)
                continue;
            uint8_t *t = &rgba[hudTexel(c.x + i, c.y + j)];
            t[0] = colour.r;
            t[1] = colour.g;
            t[2] = colour.b;
            t[3] = uint8_t(a);
        }
}

// Menu: each Single cell is one grey; each Outline cell is a bright fill inside
// a dark outline one texel wide.
void paintMenuHud(Rgba &rgba) {
    const hud::HdHudRgb grey{128u, 128u, 128u};
    const hud::HdHudRgb bright{217u, 217u, 217u};
    const hud::HdHudRgb dark{13u, 13u, 13u};
    for (const hud::HdHudCell &c : hud::hdHudCells(HudSet::Menu)) {
        if (c.layers == hud::HdHudLayers::Outline) {
            fillHud(rgba, c.x, c.y, c.x + c.w, c.y + c.h, dark);
            fillHud(rgba, c.x + 1u, c.y + 1u, c.x + c.w - 1u, c.y + c.h - 1u,
                    bright);
        } else {
            fillHud(rgba, c.x, c.y, c.x + c.w, c.y + c.h, grey);
        }
    }
}

// Text18: each cell is a white glyph over a dark copy moved by (+1, +2).
void paintText18Hud(Rgba &rgba) {
    const hud::HdHudRgb white{255u, 255u, 255u};
    const hud::HdHudRgb shade{10u, 10u, 10u};
    for (const hud::HdHudCell &c : hud::hdHudCells(HudSet::Text18)) {
        fillHud(rgba, c.x + 1u, c.y + 2u, c.x + c.w, c.y + c.h, shade);
        fillHud(rgba, c.x, c.y, c.x + c.w - 1u, c.y + c.h - 2u, white);
    }
}

size_t countFontCells(const hud::HdHudResult &r) {
    size_t n = 0;
    for (hud::HdHudCellSource s : r.cells)
        if (s == hud::HdHudCellSource::Font)
            ++n;
    return n;
}

void testHudCellTables() {
    const char *name = "hud cells";
    expectEq(name, "menu cells", hud::hdHudCells(HudSet::Menu).size(), 24u);
    expectEq(name, "text18 cells", hud::hdHudCells(HudSet::Text18).size(), 14u);
    expectEq(name, "titles cells", hud::hdHudCells(HudSet::Titles).size(), 22u);
    for (HudSet set : {HudSet::Menu, HudSet::Text18, HudSet::Titles}) {
        const auto cells = hud::hdHudCells(set);
        const auto reserved = hud::hdHudReserved(set);
        const uint32_t height = hud::hdHudAtlasHeight(set);
        for (size_t i = 0; i < cells.size(); ++i) {
            const hud::HdHudCell &c = cells[i];
            if (c.w == 0u || c.h == 0u || c.x + c.w > kHudAtlas ||
                c.y + c.h > height)
                fail(name, "cell outside the atlas");
            if (c.text == nullptr || c.text[0] == '\0')
                fail(name, "cell without text");
            for (const hud::HdHudRect &res : reserved)
                if (rectsOverlap(rectOfCell(c), res))
                    fail(name, "cell inside a reserved region");
            for (size_t j = i + 1; j < cells.size(); ++j)
                if (rectsOverlap(rectOfCell(c), rectOfCell(cells[j])))
                    fail(name, "two cells overlap");
        }
    }

    // Bounds are inclusive. Menu cell 0 is [160, 167] x [142, 159].
    if (!hud::hdHudRectInsideCell(HudSet::Menu, 160u, 167u, 142u, 159u))
        fail(name, "whole cell refused");
    if (hud::hdHudRectInsideCell(HudSet::Menu, 160u, 168u, 142u, 159u))
        fail(name, "rectangle past the right edge accepted");
    if (hud::hdHudRectInsideCell(HudSet::Menu, 159u, 167u, 142u, 159u))
        fail(name, "rectangle past the left edge accepted");
    if (hud::hdHudRectInsideCell(HudSet::Menu, 167u, 160u, 142u, 159u))
        fail(name, "inverted rectangle accepted");
    if (hud::hdHudRectInsideCell(HudSet::Menu, 160u, 167u, 142u, 256u))
        fail(name, "rectangle outside the atlas accepted");
    // Text18 cell 0 is [3, 14] x [69, 86]; HP is [2, 23] x [109, 124].
    if (!hud::hdHudRectInsideCell(HudSet::Text18, 3u, 14u, 69u, 86u))
        fail(name, "text18 whole cell refused");
    if (!hud::hdHudRectInsideCell(HudSet::Text18, 10u, 12u, 110u, 120u))
        fail(name, "text18 HP interior refused");
    // Text18 Lv: is [80, 101] x [109, 124]; its dark copy reaches column 101.
    if (!hud::hdHudRectInsideCell(HudSet::Text18, 80u, 101u, 109u, 124u))
        fail(name, "text18 Lv: refused");
    // Refused: the button icon rows (0 to 42), the coin, the cursor column, the
    // E label, and anything not inside a cell.
    if (hud::hdHudRectInsideCell(HudSet::Text18, 3u, 14u, 20u, 30u))
        fail(name, "button icon band accepted");
    if (hud::hdHudRectInsideCell(HudSet::Text18, 81u, 94u, 69u, 86u))
        fail(name, "coin accepted");
    if (hud::hdHudRectInsideCell(HudSet::Text18, 95u, 99u, 66u, 89u))
        fail(name, "cursor column accepted");
    if (hud::hdHudRectInsideCell(HudSet::Menu, 246u, 255u, 96u, 113u))
        fail(name, "E label accepted");
    if (hud::hdHudRectInsideCell(HudSet::Menu, 10u, 10u, 10u, 10u))
        fail(name, "window texel accepted");
}

void testHudHashAndRecognise() {
    const char *name = "hud hash";
    Rgba menu = blankHudAtlas();
    paintMenuHud(menu);
    Rgba text = blankHudAtlas();
    paintText18Hud(text);

    const uint64_t hm = hud::hdHudSetHash(HudSet::Menu, hudSource(menu));
    const uint64_t ht = hud::hdHudSetHash(HudSet::Text18, hudSource(text));
    if (hm == 0u || ht == 0u)
        fail(name, "zero hash for a good atlas");
    if (hm == ht)
        fail(name, "the two sets hash alike");
    expectEq(name, "stable", hud::hdHudSetHash(HudSet::Menu, hudSource(menu)),
             hm);

    // A texel outside every declared cell is not hashed; one inside is.
    Rgba outside = menu;
    outside[hudTexel(0u, 0u)] = 99u;
    expectEq(name, "outside cells", hud::hdHudSetHash(HudSet::Menu,
                                                      hudSource(outside)),
             hm);
    Rgba inside = menu;
    inside[hudTexel(160u, 142u)] = uint8_t(inside[hudTexel(160u, 142u)] ^ 0x10u);
    if (hud::hdHudSetHash(HudSet::Menu, hudSource(inside)) == hm)
        fail(name, "texel inside a cell not hashed");

    hud::HdHudSource bad = hudSource(menu);
    bad.width = 128u;
    expectEq(name, "bad size", hud::hdHudSetHash(HudSet::Menu, bad), 0u);

    for (const hud::HdHudKnownHash &k : hud::kHdHudKnownHashes)
        if (k.hash == 0u)
            fail(name, "placeholder known hash");
    if (hud::hdHudRecognise(hudSource(menu)).has_value())
        fail(name, "synthetic menu recognised");
    if (hud::hdHudRecognise(hudSource(text)).has_value())
        fail(name, "synthetic text18 recognised");
}

void testHudMeasureBoxes() {
    const char *name = "hud measure";
    const auto menuCells = hud::hdHudCells(HudSet::Menu);

    // Single cell 0: partly covered outer texels move the edges in by their
    // uncovered share. Left 0.25, right 0.5, bottom 0.6; top is whole.
    Rgba a = blankHudAtlas();
    const hud::HdHudCell c0 = menuCells[0];
    std::vector<double> col(c0.w, 1.0);
    std::vector<double> row(c0.h, 1.0);
    col[0] = 0.75;
    col[6] = 0.5;
    col[7] = 0.0;
    row[0] = 0.0;
    row[16] = 0.6;
    row[17] = 0.0;
    paintCoverage(a, c0, hud::HdHudRgb{40u, 50u, 60u}, col, row);
    hud::HdHudMeasure m = hud::hdHudMeasure(HudSet::Menu, hudSource(a));
    if (!m.ok || m.cells.size() != menuCells.size()) {
        fail(name, "menu measure not ok");
        return;
    }
    const hud::HdHudCellMeasure &s = m.cells[0];
    if (!s.total.present) {
        fail(name, "single cell not measured");
    } else {
        expectNear(name, "single left", s.total.left, 160.25, 0.01);
        expectNear(name, "single right", s.total.right, 166.5, 0.01);
        expectNear(name, "single top", s.total.top, 143.0, 0.01);
        expectNear(name, "single bottom", s.total.bottom, 158.6, 0.01);
    }
    if (s.layered)
        fail(name, "single cell layered");
    expectEq(name, "single ink r", s.ink.r, 40u);
    expectEq(name, "single ink g", s.ink.g, 50u);
    expectEq(name, "single ink b", s.ink.b, 60u);

    // Outline cell 11: total box is the outline, light box the fill inside it.
    Rgba menu = blankHudAtlas();
    paintMenuHud(menu);
    m = hud::hdHudMeasure(HudSet::Menu, hudSource(menu));
    const hud::HdHudCellMeasure &o = m.cells[11];
    expectNear(name, "outline total left", o.total.left, 156.0);
    expectNear(name, "outline total right", o.total.right, 166.0);
    expectNear(name, "outline total top", o.total.top, 128.0);
    expectNear(name, "outline total bottom", o.total.bottom, 142.0);
    expectNear(name, "outline light left", o.light.left, 157.0);
    expectNear(name, "outline light right", o.light.right, 165.0);
    expectNear(name, "outline light top", o.light.top, 129.0);
    expectNear(name, "outline light bottom", o.light.bottom, 141.0);
    if (!o.layered || !o.hasDark)
        fail(name, "outline cell not layered");
    expectEq(name, "outline bright r", o.ink.r, 217u);
    expectEq(name, "outline dark r", o.darkColour.r, 13u);
    // The outline is one texel wide on every side, so the radius is one.
    expectNear(name, "outline radius", m.outlineRadius, 1.0);

    // One colour for the set: a row painted at 150 in cell 11 does not change it.
    for (uint32_t x = 157u; x < 165u; ++x) {
        uint8_t *t = &menu[hudTexel(x, 134u)];
        t[0] = 150u;
        t[1] = 150u;
        t[2] = 150u;
    }
    m = hud::hdHudMeasure(HudSet::Menu, hudSource(menu));
    expectEq(name, "set colour kept", m.cells[11].ink.r, 217u);

    // Text18: the dark copy is the light box moved by the set's (+1, +2).
    Rgba text = blankHudAtlas();
    paintText18Hud(text);
    hud::HdHudMeasure tm = hud::hdHudMeasure(HudSet::Text18, hudSource(text));
    if (!tm.ok || tm.shadowDx != 1 || tm.shadowDy != 2)
        fail(name, "text18 shadow offset not (1, 2)");
    const hud::HdHudCellMeasure &d = tm.cells[0];
    expectNear(name, "shadow light left", d.light.left, 3.0);
    expectNear(name, "shadow light right", d.light.right, 14.0);
    expectNear(name, "shadow light bottom", d.light.bottom, 85.0);
    expectNear(name, "shadow dark left", d.dark.left, 4.0);
    expectNear(name, "shadow dark right", d.dark.right, 15.0);
    expectNear(name, "shadow dark top", d.dark.top, 71.0);
    expectNear(name, "shadow dark bottom", d.dark.bottom, 87.0);
    expectNear(name, "shadow total right", d.total.right, 15.0);
    expectNear(name, "shadow total bottom", d.total.bottom, 87.0);
    if (!d.layered || !d.hasDark)
        fail(name, "shadow cell not layered");
    expectEq(name, "shadow bright r", d.ink.r, 255u);
    expectEq(name, "shadow dark r", d.darkColour.r, 10u);

    // The Menu set has no Shadow cells, so its offset stays zero.
    const hud::HdHudMeasure mm = hud::hdHudMeasure(HudSet::Menu, hudSource(menu));
    if (mm.shadowDx != 0 || mm.shadowDy != 0)
        fail(name, "menu shadow offset not zero");
}

void testHudUpscaleSynthetic(const std::vector<uint8_t> &roboto) {
    const char *name = "hud upscale";
    Rgba a = blankHudAtlas();
    paintMenuHud(a);
    // Texel (0, 0) is outside every cell, so it is copied as it is.
    fillHud(a, 0u, 0u, 1u, 1u, hud::HdHudRgb{200u, 100u, 50u});
    const hud::HdHudResult r =
        hud::hdHudUpscale(HudSet::Menu, hudSource(a), roboto);
    if (r.status != hud::HdHudStatus::Ok) {
        fail(name, "menu status not Ok");
        return;
    }
    expectEq(name, "width", r.width, kHudOut);
    expectEq(name, "height", r.height, kHudOut);
    expectEq(name, "bytes", r.rgba.size(), size_t(kHudOut) * kHudOut * 4u);
    expectEq(name, "menu font cells", countFontCells(r), 24u);

    const auto outAt = [&r](uint32_t x, uint32_t y) {
        return &r.rgba[(size_t(y) * kHudOut + x) * 4u];
    };
    bool copied = true;
    for (uint32_t y = 0u; y < 4u; ++y)
        for (uint32_t x = 0u; x < 4u; ++x) {
            const uint8_t *t = outAt(x, y);
            if (t[0] != 200u || t[1] != 100u || t[2] != 50u || t[3] != 128u)
                copied = false;
        }
    if (!copied)
        fail(name, "copied texel changed");

    // Each declared cell: its outer texel ring is transparent, and it has ink.
    const auto cells = hud::hdHudCells(HudSet::Menu);
    for (size_t i = 0; i < cells.size(); ++i) {
        const hud::HdHudCell &c = cells[i];
        const uint32_t x0 = c.x * 4u;
        const uint32_t y0 = c.y * 4u;
        const uint32_t cw = c.w * 4u;
        const uint32_t ch = c.h * 4u;
        bool frameClear = true;
        bool inkSeen = false;
        for (uint32_t y = 0u; y < ch; ++y)
            for (uint32_t x = 0u; x < cw; ++x) {
                const uint8_t al = outAt(x0 + x, y0 + y)[3];
                const bool frame =
                    x == 0u || y == 0u || x == cw - 1u || y == ch - 1u;
                if (frame && al != 0u)
                    frameClear = false;
                if (!frame && al != 0u)
                    inkSeen = true;
            }
        if (!frameClear)
            fail(name, "a declared cell's outer texel is not transparent");
        if (!inkSeen)
            fail(name, "a declared cell has no ink");
    }

    // Cell 0 is a Single cell: every visible texel is the atlas colour.
    const hud::HdHudCell &c0 = cells[0];
    bool inkRgb = true;
    for (uint32_t y = 1u; y + 1u < c0.h * 4u; ++y)
        for (uint32_t x = 1u; x + 1u < c0.w * 4u; ++x) {
            const uint8_t *t = outAt(c0.x * 4u + x, c0.y * 4u + y);
            if (t[3] != 0u && (t[0] != 128u || t[1] != 128u || t[2] != 128u))
                inkRgb = false;
        }
    if (!inkRgb)
        fail(name, "single cell ink not the atlas colour");

    // Alpha stays within the GS scale; a transparent texel takes a colour that
    // some visible texel has.
    uint8_t maxA = 0u;
    std::set<uint32_t> visible;
    const auto keyOf = [](const uint8_t *t) {
        return (uint32_t(t[0]) << 16) | (uint32_t(t[1]) << 8) | uint32_t(t[2]);
    };
    for (size_t p = 0; p < size_t(kHudOut) * kHudOut; ++p) {
        const uint8_t *t = &r.rgba[p * 4u];
        maxA = std::max(maxA, t[3]);
        if (t[3] != 0u)
            visible.insert(keyOf(t));
    }
    if (maxA > hud::kHdHudAlphaMax)
        fail(name, "alpha above 0x80");
    bool bledFromVisible = true;
    for (size_t p = 0; p < size_t(kHudOut) * kHudOut; ++p) {
        const uint8_t *t = &r.rgba[p * 4u];
        if (t[3] == 0u && visible.count(keyOf(t)) == 0u)
            bledFromVisible = false;
    }
    if (!bledFromVisible)
        fail(name, "transparent texel with a colour no visible texel has");

    // Text18 cells all draw, too.
    Rgba b = blankHudAtlas();
    paintText18Hud(b);
    const hud::HdHudResult t = hud::hdHudUpscale(HudSet::Text18, hudSource(b), roboto);
    if (t.status != hud::HdHudStatus::Ok)
        fail(name, "text18 status not Ok");
    expectEq(name, "text18 font cells", countFontCells(t), 14u);

    // No font, a junk font, or a bad atlas: no output, the caller keeps the art.
    const hud::HdHudResult none =
        hud::hdHudUpscale(HudSet::Menu, hudSource(a), std::span<const uint8_t>());
    if (none.status != hud::HdHudStatus::NoFont || !none.rgba.empty())
        fail(name, "missing font not refused");
    const std::vector<uint8_t> junk(4096u, 0xABu);
    const hud::HdHudResult bogus =
        hud::hdHudUpscale(HudSet::Menu, hudSource(a), junk);
    if (bogus.status != hud::HdHudStatus::NoFont || !bogus.rgba.empty())
        fail(name, "junk font not refused");
    hud::HdHudSource bad = hudSource(a);
    bad.height = 128u;
    const hud::HdHudResult badAtlas = hud::hdHudUpscale(HudSet::Menu, bad, roboto);
    if (badAtlas.status != hud::HdHudStatus::BadSource || !badAtlas.rgba.empty())
        fail(name, "bad atlas not refused");
}

void testHudTextMask(const std::vector<uint8_t> &roboto) {
    const char *name = "hud text mask";
    using dq8::gfx::hdFontTextMask;
    using dq8::gfx::hdFontUsable;
    const std::vector<uint8_t> none;
    const std::vector<uint8_t> junk(4096u, 0xABu);
    if (!hdFontUsable(roboto))
        fail(name, "roboto not usable");
    if (hdFontUsable(none) || hdFontUsable(junk))
        fail(name, "empty or junk bytes usable");

    // "HP" fitted into the box [2, 22] x [3, 19] of a 24 x 24 mask. The ink's
    // extremes reach the box edges to within a texel.
    const auto m = hdFontTextMask(roboto, U"HP", 2.0, 3.0, 22.0, 19.0, 24u, 24u);
    if (!m.ok || m.width != 24u || m.height != 24u || m.alpha.size() != 576u) {
        fail(name, "HP not ok");
        return;
    }
    int lo = 99, hi = -1, top = 99, bottom = -1;
    for (uint32_t y = 0; y < m.height; ++y)
        for (uint32_t x = 0; x < m.width; ++x)
            if (m.alpha[size_t(y) * m.width + x] != 0u) {
                lo = std::min(lo, int(x));
                hi = std::max(hi, int(x));
                top = std::min(top, int(y));
                bottom = std::max(bottom, int(y));
            }
    if (lo < 1 || lo > 3)
        fail(name, "left ink not at the box edge");
    if (hi < 20 || hi > 22)
        fail(name, "right ink not at the box edge");
    if (top < 2 || top > 4)
        fail(name, "top ink not at the box edge");
    if (bottom < 17 || bottom > 19)
        fail(name, "bottom ink not at the box edge");

    if (!hdFontTextMask(roboto, U"H P", 0.0, 0.0, 20.0, 12.0, 24u, 16u).ok)
        fail(name, "string with a space not ok");
    // Refused: empty text, an empty box, an empty or oversize mask, a character
    // the font has no outline for, and an unusable font.
    if (hdFontTextMask(roboto, U"", 0.0, 0.0, 10.0, 10.0, 16u, 16u).ok)
        fail(name, "empty text ok");
    if (hdFontTextMask(roboto, U"H", 5.0, 0.0, 5.0, 10.0, 16u, 16u).ok)
        fail(name, "zero width box ok");
    if (hdFontTextMask(roboto, U"H", 0.0, 0.0, 10.0, 10.0, 0u, 16u).ok)
        fail(name, "zero width mask ok");
    if (hdFontTextMask(roboto, U"H", 0.0, 0.0, 10.0, 10.0, 4097u, 16u).ok)
        fail(name, "mask over 4096 ok");
    if (hdFontTextMask(roboto, U"\U0010FFFF", 0.0, 0.0, 10.0, 10.0, 16u, 16u).ok)
        fail(name, "character without an outline ok");
    if (hdFontTextMask(junk, U"H", 0.0, 0.0, 10.0, 10.0, 16u, 16u).ok)
        fail(name, "junk font ok");
}

const uint8_t *hudOutTexel(const hud::HdHudResult &r, uint32_t x, uint32_t y) {
    return &r.rgba[(size_t(y) * kHudOut + x) * 4u];
}

// Whether an output texel is grey v (all three channels) at the GS's full alpha.
bool isFullColour(const hud::HdHudResult &r, uint32_t x, uint32_t y, uint8_t v) {
    const uint8_t *t = hudOutTexel(r, x, y);
    return t[3] == hud::kHdHudAlphaMax && t[0] == v && t[1] == v && t[2] == v;
}

// Whether any output texel of the cell is grey v at full alpha.
bool cellHasColour(const hud::HdHudResult &r, const hud::HdHudCell &c, uint8_t v) {
    for (uint32_t y = c.y * 4u; y < (c.y + c.h) * 4u; ++y)
        for (uint32_t x = c.x * 4u; x < (c.x + c.w) * 4u; ++x)
            if (isFullColour(r, x, y, v))
                return true;
    return false;
}

// Menu outline cell 12 (the '1') is filled with two-texel strokes, apart from a
// 3 x 3 block of 115. Its output takes the set's colour, 217, all the same.
void testHudThinStrokesKeepSetColour(const std::vector<uint8_t> &roboto) {
    const char *name = "hud thin strokes";
    Rgba a = blankHudAtlas();
    paintMenuHud(a);
    const hud::HdHudCell c = hud::hdHudCells(HudSet::Menu)[12];
    fillHud(a, c.x, c.y, c.x + c.w, c.y + c.h, hud::HdHudRgb{13u, 13u, 13u});
    fillHud(a, c.x + 6u, c.y + 2u, c.x + 8u, c.y + c.h - 2u,
            hud::HdHudRgb{217u, 217u, 217u});
    fillHud(a, c.x + 1u, c.y + 6u, c.x + 4u, c.y + 9u,
            hud::HdHudRgb{115u, 115u, 115u});
    const hud::HdHudMeasure m = hud::hdHudMeasure(HudSet::Menu, hudSource(a));
    if (!m.ok) {
        fail(name, "measure not ok");
        return;
    }
    expectEq(name, "cell colour", m.cells[12].ink.r, 217u);
    const hud::HdHudResult r =
        hud::hdHudUpscale(HudSet::Menu, hudSource(a), roboto);
    if (r.status != hud::HdHudStatus::Ok) {
        fail(name, "upscale not Ok");
        return;
    }
    if (!cellHasColour(r, c, 217u))
        fail(name, "strokes drawn without the set colour");
    if (cellHasColour(r, c, 115u))
        fail(name, "block drawn in its own colour");
}

// A row of 191 inside text18 digit 0 does not change the set's colour, 255. The
// row lies over the glyph's own white, so the output must be the same as the
// output of the atlas without the row.
void testHudShadeRowKeepsSetColour(const std::vector<uint8_t> &roboto) {
    const char *name = "hud shade row";
    Rgba text = blankHudAtlas();
    paintText18Hud(text);
    const Rgba plain = text;
    const hud::HdHudCell c = hud::hdHudCells(HudSet::Text18)[0];
    fillHud(text, c.x, c.y + 8u, c.x + c.w - 1u, c.y + 9u,
            hud::HdHudRgb{191u, 191u, 191u});
    const hud::HdHudMeasure m =
        hud::hdHudMeasure(HudSet::Text18, hudSource(text));
    if (!m.ok) {
        fail(name, "measure not ok");
        return;
    }
    expectEq(name, "cell colour", m.cells[0].ink.r, 255u);
    const hud::HdHudResult r =
        hud::hdHudUpscale(HudSet::Text18, hudSource(text), roboto);
    const hud::HdHudResult ref =
        hud::hdHudUpscale(HudSet::Text18, hudSource(plain), roboto);
    if (r.status != hud::HdHudStatus::Ok || ref.status != hud::HdHudStatus::Ok) {
        fail(name, "upscale not Ok");
        return;
    }
    if (!cellHasColour(r, c, 255u))
        fail(name, "cell has no set colour");
    if (r.rgba != ref.rgba)
        fail(name, "row of 191 changes the output");
}

// Whether the cell's full-alpha texels are mostly grey `set`: at least one, and
// ten times as many as grey `other`. An antialiased edge between the set colour
// and a dark layer can land on any grey, so a few stray texels of `other` pass.
bool colourDominates(const hud::HdHudResult &r, const hud::HdHudCell &c, uint8_t set,
                     uint8_t other) {
    size_t n = 0;
    size_t m = 0;
    for (uint32_t y = c.y * 4u; y < (c.y + c.h) * 4u; ++y)
        for (uint32_t x = c.x * 4u; x < (c.x + c.w) * 4u; ++x) {
            if (isFullColour(r, x, y, set))
                ++n;
            else if (isFullColour(r, x, y, other))
                ++m;
        }
    return n > 0 && n >= 10u * m;
}

// A whole light cell at 200 takes the set's colour, not its own. The set colour
// is the mode over every layered cell, and the other cells still hold it: menu
// cell 11 (an outline digit) keeps 217 and Text18 cell 0 (a shadowed digit)
// keeps its set colour, 255 in this fixture.
void testHudWholeLightCellKeepsSetColour(const std::vector<uint8_t> &roboto) {
    const char *name = "hud light cell";
    const hud::HdHudRgb light{200u, 200u, 200u};
    {
        Rgba a = blankHudAtlas();
        paintMenuHud(a);
        const hud::HdHudCell c = hud::hdHudCells(HudSet::Menu)[11];
        fillHud(a, c.x + 1u, c.y + 1u, c.x + c.w - 1u, c.y + c.h - 1u, light);
        const hud::HdHudMeasure m = hud::hdHudMeasure(HudSet::Menu, hudSource(a));
        if (!m.ok)
            fail(name, "menu measure not ok");
        else
            expectEq(name, "menu set colour kept", m.cells[11].ink.r, 217u);
        const hud::HdHudResult r =
            hud::hdHudUpscale(HudSet::Menu, hudSource(a), roboto);
        if (r.status != hud::HdHudStatus::Ok) {
            fail(name, "menu upscale not Ok");
        } else {
            if (!colourDominates(r, c, 217u, 200u))
                fail(name, "menu light cell drawn in its own colour");
        }
    }
    {
        Rgba t = blankHudAtlas();
        paintText18Hud(t);
        const hud::HdHudCell c = hud::hdHudCells(HudSet::Text18)[0];
        fillHud(t, c.x, c.y, c.x + c.w - 1u, c.y + c.h - 2u, light);
        const hud::HdHudMeasure m =
            hud::hdHudMeasure(HudSet::Text18, hudSource(t));
        if (!m.ok)
            fail(name, "text18 measure not ok");
        else
            expectEq(name, "text18 set colour kept", m.cells[0].ink.r, 255u);
        const hud::HdHudResult r =
            hud::hdHudUpscale(HudSet::Text18, hudSource(t), roboto);
        if (r.status != hud::HdHudStatus::Ok) {
            fail(name, "text18 upscale not Ok");
        } else {
            if (!colourDominates(r, c, 255u, 200u))
                fail(name, "text18 light cell drawn in its own colour");
        }
    }
}

// The outline of every Outline cell is continuous: beside each fill texel (the
// set's colour, full alpha) that has a non-fill neighbour, the neighbour and the
// texel two out along that axis both have alpha 96 or more.
void testHudOutlineContinuous(const std::vector<uint8_t> &roboto) {
    const char *name = "hud outline";
    Rgba a = blankHudAtlas();
    paintMenuHud(a);
    const hud::HdHudResult r =
        hud::hdHudUpscale(HudSet::Menu, hudSource(a), roboto);
    if (r.status != hud::HdHudStatus::Ok) {
        fail(name, "upscale not Ok");
        return;
    }
    const auto alphaAt = [&r](int x, int y) {
        return int(r.rgba[(size_t(y) * kHudOut + size_t(x)) * 4u + 3u]);
    };
    const auto fillAt = [&r](int x, int y) {
        return isFullColour(r, uint32_t(x), uint32_t(y), 217u);
    };
    const int dxs[4] = {1, -1, 0, 0};
    const int dys[4] = {0, 0, 1, -1};
    int fills = 0;
    int gaps = 0;
    for (const hud::HdHudCell &c : hud::hdHudCells(HudSet::Menu)) {
        if (c.layers != hud::HdHudLayers::Outline)
            continue;
        const int x0 = int(c.x * 4u);
        const int y0 = int(c.y * 4u);
        const int x1 = int((c.x + c.w) * 4u);
        const int y1 = int((c.y + c.h) * 4u);
        for (int y = y0 + 1; y < y1 - 1; ++y)
            for (int x = x0 + 1; x < x1 - 1; ++x) {
                if (!fillAt(x, y))
                    continue;
                ++fills;
                for (int k = 0; k < 4; ++k) {
                    const int nx = x + dxs[k];
                    const int ny = y + dys[k];
                    if (fillAt(nx, ny))
                        continue;
                    const int fx = x + 2 * dxs[k];
                    const int fy = y + 2 * dys[k];
                    const bool inside = fx >= 0 && fy >= 0 &&
                                        fx < int(kHudOut) && fy < int(kHudOut);
                    if (!inside || alphaAt(nx, ny) < 96 || alphaAt(fx, fy) < 96)
                        ++gaps;
                }
            }
    }
    if (fills == 0)
        fail(name, "no fill texels found");
    if (gaps != 0) {
        std::printf("FAIL: %s: %d outline gap(s) beside the fill\n", name, gaps);
        ++g_failures;
    }
}

// The HUD loader: the first usable of seguisb, trebucbd and arialbd under
// %SystemRoot%\Fonts, then the bundled Liberation Sans Bold. The candidate order
// is Windows only (see testLoaderSkipsUnusable). On both platforms a forced file
// is the only candidate, and with nothing under SystemRoot Linux uses the bundled
// sans.
void testHudLoader(const std::vector<uint8_t> &roboto,
                   const std::vector<uint8_t> &sans) {
    const char *name = "hud loader";
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / "dq8_hd_hud_loader_test";
    const fs::path fonts = dir / "Fonts";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(fonts, ec);

    // seguisb.ttf is junk, so the loader must skip it and take trebucbd.ttf.
    const std::vector<uint8_t> junk(4096u, 0xABu);
    std::ofstream(fonts / "seguisb.ttf", std::ios::binary)
        .write(reinterpret_cast<const char *>(junk.data()),
               static_cast<std::streamsize>(junk.size()));
    std::ofstream(fonts / "trebucbd.ttf", std::ios::binary)
        .write(reinterpret_cast<const char *>(roboto.data()),
               static_cast<std::streamsize>(roboto.size()));

    // Save the environment; an empty value removes a variable.
    const char *oldRoot = std::getenv("SystemRoot");
    const char *oldForced = std::getenv("DQ8_HD_HUD_FONT_FILE");
    const std::string savedRoot = oldRoot ? oldRoot : "";
    const std::string savedForced = oldForced ? oldForced : "";

#if defined(_WIN32)
    setEnv("SystemRoot", dir.string());
    setEnv("DQ8_HD_HUD_FONT_FILE", "");
    const hud::HdHudFontFile found = hud::hdHudLoadFont();
    if (found.bytes.size() != roboto.size() ||
        fs::path(found.path).filename().string() != "trebucbd.ttf")
        fail(name, "candidate order or unusable skip");
#else
    std::printf("hud loader: candidate order under SystemRoot is Windows only\n");
#endif

    // Nothing under SystemRoot. Windows loads nothing; Linux uses the bundled
    // Liberation Sans Bold, which must be the file given as argument.
    setEnv("SystemRoot", (dir / "NoFonts").string());
    setEnv("DQ8_HD_HUD_FONT_FILE", "");
    const hud::HdHudFontFile bundled = hud::hdHudLoadFont();
    const std::span<const uint8_t> builtin = dq8::gfx::hdFontBuiltinSansBold();
    if (!kBuiltinFontsExpected) {
        expectEq(name, "no fonts, bytes", bundled.bytes.size(), 0u);
    } else {
        if (bundled.path != "<built-in>")
            fail(name, "bundled sans not used when no system font serves");
        if (!sameBytes(builtin, sans))
            fail(name, "bundled sans differs from LiberationSans-Bold.ttf");
    }

    // A forced path is the only candidate, so a junk or missing one loads
    // nothing, with or without the bundled font.
    setEnv("DQ8_HD_HUD_FONT_FILE", (fonts / "seguisb.ttf").string());
    expectEq(name, "forced junk bytes", hud::hdHudLoadFont().bytes.size(), 0u);

    setEnv("DQ8_HD_HUD_FONT_FILE", (fonts / "trebucbd.ttf").string());
    expectEq(name, "forced usable bytes", hud::hdHudLoadFont().bytes.size(),
             roboto.size());

    setEnv("DQ8_HD_HUD_FONT_FILE", (fonts / "missing.ttf").string());
    expectEq(name, "forced missing bytes", hud::hdHudLoadFont().bytes.size(),
             0u);

    setEnv("DQ8_HD_HUD_FONT_FILE", savedForced);
    setEnv("SystemRoot", savedRoot);
    fs::remove_all(dir, ec);
}

// ---------------------------------------------------------------------------
// HUD titles atlas (256 x 512): Single cells in their own colours, the cells
// that contain the drawn rectangles of the capture, rows past 255, wrong sizes,
// the bleed kept inside the cells, and the red of "Cannot be equipped".
// ---------------------------------------------------------------------------

// Index of the Titles cell with this text, or -1.
int titlesCellIndex(const char *text) {
    const auto cells = hud::hdHudCells(HudSet::Titles);
    for (size_t i = 0; i < cells.size(); ++i)
        if (std::string(cells[i].text) == text)
            return static_cast<int>(i);
    return -1;
}

// Each Titles cell holds a box of its own colour inside it: red for "Cannot be
// equipped", grey for the rest.
void paintTitlesHud(Rgba &rgba) {
    const hud::HdHudRgb grey{128u, 128u, 128u};
    const hud::HdHudRgb red{211u, 34u, 41u};
    for (const hud::HdHudCell &c : hud::hdHudCells(HudSet::Titles)) {
        const bool isRed = std::string(c.text) == "Cannot be equipped";
        fillHud(rgba, c.x + 2u, c.y + 4u, c.x + c.w - 2u, c.y + c.h - 4u,
                isRed ? red : grey);
    }
}

void testHudTitlesCells() {
    const char *name = "hud titles cells";
    const auto cells = hud::hdHudCells(HudSet::Titles);
    const auto reserved = hud::hdHudReserved(HudSet::Titles);
    for (size_t i = 0; i < cells.size(); ++i) {
        const hud::HdHudCell &c = cells[i];
        if (c.w == 0u || c.h == 0u || c.x + c.w > kHudAtlas ||
            c.y + c.h > hud::hdHudAtlasHeight(HudSet::Titles))
            fail(name, "cell outside the 256 x 512 atlas");
        // From y 384 down the atlas is other textures.
        if (c.y + c.h > 384u)
            fail(name, "cell reaches the other textures below y 384");
        if (c.layers != hud::HdHudLayers::Single)
            fail(name, "title cell is not Single");
        if (c.text == nullptr || c.text[0] == '\0')
            fail(name, "cell without text");
        for (const hud::HdHudRect &res : reserved)
            if (rectsOverlap(rectOfCell(c), res))
                fail(name, "cell inside a reserved region");
        for (size_t j = i + 1; j < cells.size(); ++j)
            if (rectsOverlap(rectOfCell(c), rectOfCell(cells[j])))
                fail(name, "two Titles cells overlap");
    }

    // Text with a space: "Battle Log" is one cell, and its text keeps the space.
    const int battle = titlesCellIndex("Battle Log");
    if (battle < 0)
        fail(name, "Battle Log cell missing");
    else if (std::string(cells[size_t(battle)].text).find(' ') == std::string::npos)
        fail(name, "Battle Log text lost its space");

    // The rectangles the capture draws, end exclusive, lie inside their cells.
    // Attack and Defence are drawn 40 and 50 wide.
    struct Drawn {
        const char *what;
        uint32_t minU, maxU, minV, maxV;
    };
    const Drawn drawn[] = {
        {"Items", 60u, 157u, 128u, 157u},
        {"Magic", 60u, 157u, 158u, 187u},
        {"Attributes", 60u, 157u, 188u, 217u},
        {"Misc.", 158u, 255u, 158u, 187u},
        {"Attack", 0u, 39u, 182u, 199u},
        {"Defence", 0u, 49u, 200u, 217u},
    };
    for (const Drawn &d : drawn)
        if (!hud::hdHudRectInsideCell(HudSet::Titles, d.minU, d.maxU, d.minV, d.maxV)) {
            std::printf("FAIL: %s: %s drawn rectangle is not inside its cell\n", name,
                        d.what);
            ++g_failures;
        }
}

void testHudTitlesSize(const std::vector<uint8_t> &roboto) {
    const char *name = "hud titles size";
    expectEq(name, "menu height", hud::hdHudAtlasHeight(HudSet::Menu), 256u);
    expectEq(name, "text18 height", hud::hdHudAtlasHeight(HudSet::Text18), 256u);
    expectEq(name, "titles height", hud::hdHudAtlasHeight(HudSet::Titles), 512u);

    // Rows past 255 are inside the Titles atlas; Menu and Text18 stop at 255.
    if (!hud::hdHudRectInsideCell(HudSet::Titles, 158u, 255u, 284u, 313u))
        fail(name, "Exchange with V past 255 refused");
    if (hud::hdHudRectInsideCell(HudSet::Titles, 158u, 255u, 284u, 314u))
        fail(name, "rectangle below the Exchange cell accepted");
    if (hud::hdHudRectInsideCell(HudSet::Titles, 0u, 127u, 254u, 512u))
        fail(name, "V past the 512-row atlas accepted");
    if (hud::hdHudRectInsideCell(HudSet::Menu, 160u, 167u, 142u, 300u))
        fail(name, "Menu V past its 256 rows accepted");
    if (hud::hdHudRectInsideCell(HudSet::Text18, 3u, 14u, 69u, 300u))
        fail(name, "Text18 V past its 256 rows accepted");

    // A 256 x 256 atlas is no Titles atlas, and a 256 x 512 one is no Menu atlas.
    const Rgba square = blankHudAtlas();
    Rgba tall = blankHudAtlas(512u);
    paintMenuHud(tall);
    const hud::HdHudSource squareSrc = hudSource(square);
    const hud::HdHudSource tallSrc = hudSource(tall, 512u);
    if (hud::hdHudUpscale(HudSet::Titles, squareSrc, roboto).status !=
        hud::HdHudStatus::BadSource)
        fail(name, "256 x 256 atlas accepted as Titles");
    if (hud::hdHudUpscale(HudSet::Menu, tallSrc, roboto).status !=
        hud::HdHudStatus::BadSource)
        fail(name, "256 x 512 atlas accepted as Menu");
    if (hud::hdHudUpscale(HudSet::Text18, tallSrc, roboto).status !=
        hud::HdHudStatus::BadSource)
        fail(name, "256 x 512 atlas accepted as Text18");
    if (hud::hdHudSetHash(HudSet::Titles, squareSrc) != 0u)
        fail(name, "256 x 256 atlas hashed as Titles");
    if (hud::hdHudSetHash(HudSet::Menu, tallSrc) != 0u)
        fail(name, "256 x 512 atlas hashed as Menu");
    if (hud::hdHudMeasure(HudSet::Titles, squareSrc).ok)
        fail(name, "256 x 256 atlas measured as Titles");
    // Declared 512 rows, but only the data of 256.
    hud::HdHudSource shortSrc;
    shortSrc.rgba = std::span<const uint8_t>(square);
    shortSrc.height = 512u;
    if (hud::hdHudUpscale(HudSet::Titles, shortSrc, roboto).status !=
        hud::HdHudStatus::BadSource)
        fail(name, "short Titles atlas accepted");
    // Recognition tries only the sets of the atlas's height, and this layout is
    // none of the known contents.
    if (hud::hdHudRecognise(tallSrc).has_value())
        fail(name, "tall Menu layout recognised");
}

void testHudTitlesUpscale(const std::vector<uint8_t> &roboto) {
    const char *name = "hud titles upscale";
    Rgba a = blankHudAtlas(512u);
    paintTitlesHud(a);
    // In the text band, outside every cell: transparent, with a colour of its own.
    fillHud(a, 10u, 250u, 11u, 251u, hud::HdHudRgb{9u, 8u, 7u}, 0u);
    // Below y 384 is another texture: an opaque block, copied as it is.
    fillHud(a, 200u, 400u, 230u, 420u, hud::HdHudRgb{200u, 100u, 50u});

    const hud::HdHudResult r =
        hud::hdHudUpscale(HudSet::Titles, hudSource(a, 512u), roboto);
    if (r.status != hud::HdHudStatus::Ok) {
        fail(name, "titles status not Ok");
        return;
    }
    expectEq(name, "width", r.width, kHudOut);
    expectEq(name, "height", r.height, 2048u);
    expectEq(name, "bytes", r.rgba.size(), size_t(kHudOut) * 2048u * 4u);
    expectEq(name, "font cells", countFontCells(r), 22u);

    // Each cell keeps a transparent outer ring of output texels, and has ink.
    const auto cells = hud::hdHudCells(HudSet::Titles);
    for (const hud::HdHudCell &c : cells) {
        const uint32_t x0 = c.x * 4u;
        const uint32_t y0 = c.y * 4u;
        const uint32_t cw = c.w * 4u;
        const uint32_t ch = c.h * 4u;
        bool frameClear = true;
        bool inkSeen = false;
        for (uint32_t y = 0u; y < ch; ++y)
            for (uint32_t x = 0u; x < cw; ++x) {
                const uint8_t al = hudOutTexel(r, x0 + x, y0 + y)[3];
                const bool frame = x == 0u || y == 0u || x == cw - 1u || y == ch - 1u;
                if (frame && al != 0u)
                    frameClear = false;
                if (!frame && al != 0u)
                    inkSeen = true;
            }
        if (!frameClear)
            fail(name, "a Titles cell's outer texel is not transparent");
        if (!inkSeen)
            fail(name, "a Titles cell has no ink");
    }

    // "Battle Log" has a space in its text and is drawn from the font. So is the
    // cell at rows past 255.
    const int battle = titlesCellIndex("Battle Log");
    if (battle < 0 || r.cells[size_t(battle)] != hud::HdHudCellSource::Font)
        fail(name, "Battle Log not drawn from the font");
    const int exchange = titlesCellIndex("Exchange");
    if (exchange < 0 || r.cells[size_t(exchange)] != hud::HdHudCellSource::Font)
        fail(name, "Exchange (rows past 255) not drawn from the font");

    // The bleed stays inside the cells: the texel outside them keeps its colour.
    bool outsideKept = true;
    for (uint32_t y = 1000u; y < 1004u; ++y)
        for (uint32_t x = 40u; x < 44u; ++x) {
            const uint8_t *t = hudOutTexel(r, x, y);
            if (t[0] != 9u || t[1] != 8u || t[2] != 7u || t[3] != 0u)
                outsideKept = false;
        }
    if (!outsideKept)
        fail(name, "bleed reached a texel outside the cells");

    // The texture below y 384 is copied as it is: alpha 0x80 and its colour.
    bool belowKept = true;
    for (uint32_t y = 1600u; y < 1680u; ++y)
        for (uint32_t x = 800u; x < 920u; ++x) {
            const uint8_t *t = hudOutTexel(r, x, y);
            if (t[0] != 200u || t[1] != 100u || t[2] != 50u || t[3] != 0x80u)
                belowKept = false;
        }
    if (!belowKept)
        fail(name, "texture below y 384 changed");

    uint8_t maxA = 0u;
    for (size_t p = 0; p < size_t(kHudOut) * 2048u; ++p)
        maxA = std::max(maxA, r.rgba[p * 4u + 3u]);
    if (maxA > hud::kHdHudAlphaMax)
        fail(name, "alpha above 0x80");
}

void testHudTitlesColour(const std::vector<uint8_t> &roboto) {
    const char *name = "hud titles colour";
    Rgba a = blankHudAtlas(512u);
    paintTitlesHud(a);
    const hud::HdHudSource src = hudSource(a, 512u);
    const hud::HdHudMeasure m = hud::hdHudMeasure(HudSet::Titles, src);
    const hud::HdHudResult r = hud::hdHudUpscale(HudSet::Titles, src, roboto);
    if (!m.ok || r.status != hud::HdHudStatus::Ok) {
        fail(name, "measure or upscale not Ok");
        return;
    }
    const int red = titlesCellIndex("Cannot be equipped");
    const int grey = titlesCellIndex("Items");
    if (red < 0 || grey < 0) {
        fail(name, "cell missing");
        return;
    }
    expectEq(name, "red ink r", m.cells[size_t(red)].ink.r, 211u);
    expectEq(name, "red ink g", m.cells[size_t(red)].ink.g, 34u);
    expectEq(name, "red ink b", m.cells[size_t(red)].ink.b, 41u);
    expectEq(name, "grey ink r", m.cells[size_t(grey)].ink.r, 128u);

    // Every visible texel of the red cell is its red, and the grey cell's are grey.
    const auto cells = hud::hdHudCells(HudSet::Titles);
    // Counts the visible texels of a cell, and how many are exactly the red and
    // how many are grey.
    const auto tally = [&r](const hud::HdHudCell &c, size_t &nVisible, size_t &nRed,
                            size_t &nGrey) {
        nVisible = nRed = nGrey = 0;
        for (uint32_t y = c.y * 4u; y < (c.y + c.h) * 4u; ++y)
            for (uint32_t x = c.x * 4u; x < (c.x + c.w) * 4u; ++x) {
                const uint8_t *t = hudOutTexel(r, x, y);
                if (t[3] == 0u)
                    continue;
                ++nVisible;
                if (t[0] == 211u && t[1] == 34u && t[2] == 41u)
                    ++nRed;
                if (t[0] == t[1] && t[1] == t[2])
                    ++nGrey;
            }
    };
    size_t visible = 0, nRed = 0, nGrey = 0;
    tally(cells[size_t(red)], visible, nRed, nGrey);
    if (visible == 0u || nRed != visible)
        fail(name, "red cell is not drawn in its own red");
    tally(cells[size_t(grey)], visible, nRed, nGrey);
    if (visible == 0u || nGrey != visible)
        fail(name, "grey cell is not drawn in its own grey");
}

// The bundled fonts draw the HUD: Menu and Text18 with the sans, Titles with the
// serif. Every cell of each set must come from the font, not from the game's art.
void testHudBundledFonts(const std::vector<uint8_t> &serif,
                         const std::vector<uint8_t> &sans) {
    const char *name = "hud bundled fonts";
    {
        Rgba a = blankHudAtlas();
        paintMenuHud(a);
        const hud::HdHudResult r =
            hud::hdHudUpscale(HudSet::Menu, hudSource(a), sans);
        if (r.status != hud::HdHudStatus::Ok)
            fail(name, "menu status not Ok");
        expectEq(name, "menu font cells", countFontCells(r),
                 hud::hdHudCells(HudSet::Menu).size());
    }
    {
        Rgba t = blankHudAtlas();
        paintText18Hud(t);
        const hud::HdHudResult r =
            hud::hdHudUpscale(HudSet::Text18, hudSource(t), sans);
        if (r.status != hud::HdHudStatus::Ok)
            fail(name, "text18 status not Ok");
        expectEq(name, "text18 font cells", countFontCells(r),
                 hud::hdHudCells(HudSet::Text18).size());
    }
    {
        Rgba a = blankHudAtlas(512u);
        paintTitlesHud(a);
        const hud::HdHudResult r =
            hud::hdHudUpscale(HudSet::Titles, hudSource(a, 512u), serif);
        if (r.status != hud::HdHudStatus::Ok)
            fail(name, "titles status not Ok");
        expectEq(name, "titles font cells", countFontCells(r),
                 hud::hdHudCells(HudSet::Titles).size());
    }
}

} // namespace

int main(int argc, char **argv) {
    if (argc < 4) {
        std::printf("usage: dq8-hd-font-tests <Roboto-Medium.ttf> "
                    "<LiberationSerif-Bold.ttf> <LiberationSans-Bold.ttf>\n");
        return 1;
    }
    const std::vector<uint8_t> roboto = dq8::gfx::hdFontReadFile(argv[1]);
    if (roboto.empty()) {
        std::printf("FAIL: cannot read %s\n", argv[1]);
        return 1;
    }
    const std::vector<uint8_t> serif = dq8::gfx::hdFontReadFile(argv[2]);
    if (serif.empty()) {
        std::printf("FAIL: cannot read %s\n", argv[2]);
        return 1;
    }
    const std::vector<uint8_t> sans = dq8::gfx::hdFontReadFile(argv[3]);
    if (sans.empty()) {
        std::printf("FAIL: cannot read %s\n", argv[3]);
        return 1;
    }

    testLayoutCodepoints();
    testMeasureMatchesDrawnBoxes();
    testInkInsideBoxAndFrame(roboto);
    testCopyKeepsOriginal();
    testPaletteMultiColourRefused();
    testBadSourceRefused();
    testTtcMatchesTtf(roboto);
    testBadFontsDoNotCrash(roboto);
    testNibbleMatchesByte(roboto);
    testRegionHash();
    testLoaderHandlesMissing();
    testGlyphWidths(roboto);
    testFrameBorders(roboto);
    testSecondaryOnlyMatchesPrimary(roboto);
    testCorruptCmapRefused(roboto);
    testOriginAndLimits(roboto);
    testLoaderSkipsUnusable(roboto, serif);
    testBundledFonts(serif, sans);
    testHudCellTables();
    testHudHashAndRecognise();
    testHudMeasureBoxes();
    testHudUpscaleSynthetic(roboto);
    testHudOutlineContinuous(roboto);
    testHudThinStrokesKeepSetColour(roboto);
    testHudShadeRowKeepsSetColour(roboto);
    testHudWholeLightCellKeepsSetColour(roboto);
    testHudTextMask(roboto);
    testHudLoader(roboto, sans);
    testHudTitlesCells();
    testHudTitlesSize(roboto);
    testHudTitlesUpscale(roboto);
    testHudTitlesColour(roboto);
    testHudBundledFonts(serif, sans);

    if (g_failures != 0) {
        std::printf("hd-font: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("hd-font: all cases passed\n");
    return 0;
}
