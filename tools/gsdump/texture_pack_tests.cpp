// gs_texture_pack on its own: the region key, the PNG size and alpha rules, the
// regioes.txt parser, and the lookup. No device and no PNG decoder are needed.
// The fixed key values were computed by an independent script from the spec.

#include "gfx/gs/gs_texture_pack.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <system_error>
#include <vector>

namespace {

using dq8::gfx::GsTexturePackCell;
using dq8::gfx::GsTexturePackFilter;
using dq8::gfx::GsTexturePackIndex;
using dq8::gfx::GsTexturePackRect;
using Rgba = std::vector<uint8_t>;

int g_failures = 0;

void fail(const char *name, const std::string &what) {
    std::printf("FAIL: %s: %s\n", name, what.c_str());
    ++g_failures;
}

void expect(const char *name, bool ok, const std::string &what) {
    if (!ok)
        fail(name, what);
}

void expectEq(const char *name, const std::string &field, uint64_t actual, uint64_t expected) {
    if (actual != expected) {
        char buf[200];
        std::snprintf(buf, sizeof(buf), "%s = 0x%llx, expected 0x%llx", field.c_str(),
                      static_cast<unsigned long long>(actual),
                      static_cast<unsigned long long>(expected));
        fail(name, buf);
    }
}

// Deterministic pseudo-random RGBA8 art. Alpha stays on the GS scale, 0..0x80.
Rgba makeArt(uint32_t width, uint32_t height, uint32_t seed) {
    Rgba out(static_cast<size_t>(width) * height * 4u);
    uint32_t state = seed * 2654435761u + 1u;
    for (size_t i = 0u; i < out.size(); i += 4u) {
        state = state * 1664525u + 1013904223u;
        out[i + 0u] = static_cast<uint8_t>(state >> 24u);
        out[i + 1u] = static_cast<uint8_t>(state >> 16u);
        out[i + 2u] = static_cast<uint8_t>(state >> 8u);
        out[i + 3u] = static_cast<uint8_t>((state >> 4u) % 129u);
    }
    return out;
}

// Copies a texel rectangle out of a texture that is textureWidth texels wide.
Rgba crop(const Rgba &texture, uint32_t textureWidth, const GsTexturePackRect &r) {
    Rgba out(static_cast<size_t>(r.width()) * r.height() * 4u);
    const size_t rowBytes = static_cast<size_t>(r.width()) * 4u;
    for (uint32_t y = 0u; y < r.height(); ++y)
        std::memcpy(out.data() + y * rowBytes,
                    texture.data() + (static_cast<size_t>(r.y0 + y) * textureWidth + r.x0) * 4u,
                    rowBytes);
    return out;
}

uint64_t keyOf(const Rgba &rgba, uint32_t width, uint32_t height) {
    return dq8::gfx::gsTexturePackRegionKey(rgba.data(), width, height);
}

bool sameRect(const GsTexturePackRect &a, const GsTexturePackRect &b) {
    return a.x0 == b.x0 && a.y0 == b.y0 && a.x1 == b.x1 && a.y1 == b.y1;
}

// ---------------------------------------------------------------------------
// Region key

void testFixedKeys() {
    const char *name = "fixed keys";
    Rgba gradient(16u * 16u * 4u);
    for (uint32_t y = 0u; y < 16u; ++y)
        for (uint32_t x = 0u; x < 16u; ++x) {
            uint8_t *t = gradient.data() + (y * 16u + x) * 4u;
            t[0] = static_cast<uint8_t>(x * 16u);
            t[1] = static_cast<uint8_t>(y * 16u);
            t[2] = static_cast<uint8_t>((x ^ y) * 16u);
            t[3] = 0x80u;
        }
    expectEq(name, "tile(0,0) of gradient",
             dq8::gfx::gsTexturePackTileHash(gradient.data(), 16u, 16u, 0u, 0u),
             0xbef2c82c47653f60ull);
    expectEq(name, "gradient 16x16", keyOf(gradient, 16u, 16u), 0xd22ab6e5146d3edaull);

    const Rgba zeros16x16(16u * 16u * 4u, 0u);
    const Rgba zeros16x32(16u * 32u * 4u, 0u);
    const Rgba zeros32x16(32u * 16u * 4u, 0u);
    expectEq(name, "zeros 16x16", keyOf(zeros16x16, 16u, 16u), 0xbefca7a065b78518ull);
    expectEq(name, "zeros 16x32", keyOf(zeros16x32, 16u, 32u), 0x5bedec262a024077ull);
    expectEq(name, "zeros 32x16", keyOf(zeros32x16, 32u, 16u), 0x76379ae505cf40d7ull);
    expectEq(name, "empty 0x0", dq8::gfx::gsTexturePackRegionKey(nullptr, 0u, 0u),
             0x47fe0d7eaf8e51e3ull);
}

void testSameArtElsewhere() {
    const char *name = "same art, other place";
    constexpr uint32_t kTex = 64u;
    const Rgba texture = makeArt(kTex, kTex, 7u);
    Rgba moved = texture;
    // Copy the art at (0,0) to (32,48) in a second texture.
    for (uint32_t y = 0u; y < 16u; ++y)
        std::memcpy(moved.data() + (static_cast<size_t>(48u + y) * kTex + 32u) * 4u,
                    texture.data() + static_cast<size_t>(y) * kTex * 4u, 16u * 4u);
    const Rgba home = crop(texture, kTex, {0u, 0u, 16u, 16u});
    const Rgba away = crop(moved, kTex, {32u, 48u, 48u, 64u});
    expect(name, home == away, "setup: the two crops differ");
    expectEq(name, "key", keyOf(away, 16u, 16u), keyOf(home, 16u, 16u));
}

// Every single-texel change must move the key: a changed alpha byte, or one bit
// of colour, at every texel of two sizes (one with clipped edge blocks).
void testEveryTexelChangesKey() {
    const char *name = "one texel changes the key";
    const uint32_t sizes[2][2] = {{32u, 32u}, {20u, 18u}};
    for (const auto &size : sizes) {
        const uint32_t w = size[0];
        const uint32_t h = size[1];
        const Rgba base = makeArt(w, h, 3u + w);
        const uint64_t baseKey = keyOf(base, w, h);
        const std::string label = std::to_string(w) + "x" + std::to_string(h);
        uint64_t alphaSame = 0u;
        uint64_t colourSame = 0u;
        for (uint32_t i = 0u; i < w * h; ++i) {
            Rgba alpha = base;
            alpha[i * 4u + 3u] ^= 1u;
            if (keyOf(alpha, w, h) == baseKey)
                ++alphaSame;
            Rgba colour = base;
            colour[i * 4u + 1u] ^= 0x01u;
            if (keyOf(colour, w, h) == baseKey)
                ++colourSame;
        }
        expectEq(name, "alpha-only changes that kept the key (" + label + ")", alphaSame, 0u);
        expectEq(name, "colour changes that kept the key (" + label + ")", colourSame, 0u);
    }
}

// Texels outside a region must not move its key.
void testNeighbourDoesNotChangeKey() {
    const char *name = "neighbouring texels";
    constexpr uint32_t kTex = 64u;
    const GsTexturePackRect cell{16u, 16u, 48u, 48u};
    const Rgba texture = makeArt(kTex, kTex, 11u);
    const uint64_t before = keyOf(crop(texture, kTex, cell), 32u, 32u);

    Rgba changed = texture;
    for (uint32_t y = 0u; y < kTex; ++y)
        for (uint32_t x = 0u; x < kTex; ++x) {
            const bool inside = x >= cell.x0 && x < cell.x1 && y >= cell.y0 && y < cell.y1;
            if (inside)
                continue;
            for (uint32_t c = 0u; c < 4u; ++c)
                changed[(static_cast<size_t>(y) * kTex + x) * 4u + c] ^= 0x5au;
        }
    expectEq(name, "key after every neighbour changed",
             keyOf(crop(changed, kTex, cell), 32u, 32u), before);

    Rgba inside = texture;
    inside[(static_cast<size_t>(20u) * kTex + 20u) * 4u] ^= 1u;
    expect(name, keyOf(crop(inside, kTex, cell), 32u, 32u) != before,
           "a texel inside the region did not change its key");
}

// A block clipped at the right and bottom edge hashes exactly like the same
// texels taken as an image of their own.
void testClippedTileEqualsBlock() {
    const char *name = "clipped edge block";
    const Rgba image = makeArt(20u, 18u, 5u);
    const Rgba block = crop(image, 20u, {16u, 16u, 20u, 18u});
    expectEq(name, "tile(16,16) of 20x18 vs its 4x2 block",
             dq8::gfx::gsTexturePackTileHash(image.data(), 20u, 18u, 16u, 16u),
             dq8::gfx::gsTexturePackTileHash(block.data(), 4u, 2u, 0u, 0u));
}

// Byte offset of the texel at raster index `texel` (0..255) of the 16x16 block whose
// top-left texel is (x, y), in a texture width texels wide.
size_t blockTexelOffset(uint32_t width, uint32_t x, uint32_t y, uint32_t texel) {
    return ((static_cast<size_t>(y) + texel / 16u) * width + x + texel % 16u) * 4u;
}

// The FNV word hash this replaced kept the hash of a block when alpha went 0 <-> 0x80
// on three texels in a row, for every block and every odd starting texel. Each case
// below flips high bits of a few texels at every position of every block of a 64x64
// texture, and the block hash must move every time.
void testHighBitPatterns() {
    const char *name = "high-bit changes move the tile hash";
    constexpr uint32_t kTex = 64u;
    Rgba base = makeArt(kTex, kTex, 23u);
    // Alpha is 0 or 0x80, the two ends of the alternation.
    for (size_t t = 0u; t < static_cast<size_t>(kTex) * kTex; ++t)
        base[t * 4u + 3u] = (base[t * 4u + 3u] & 1u) != 0u ? 0x80u : 0u;

    struct Flip {
        uint32_t texel;  // raster index inside the 16x16 block
        uint32_t byte;   // 0 = red, 3 = alpha
        uint8_t mask;
    };
    const struct {
        const char *label;
        std::vector<Flip> flips;
    } patterns[] = {
        {"alpha, 3 consecutive texels", {{0u, 3u, 0x80u}, {1u, 3u, 0x80u}, {2u, 3u, 0x80u}}},
        {"alpha, 2 consecutive texels", {{0u, 3u, 0x80u}, {1u, 3u, 0x80u}}},
        {"alpha, 4 consecutive texels",
         {{0u, 3u, 0x80u}, {1u, 3u, 0x80u}, {2u, 3u, 0x80u}, {3u, 3u, 0x80u}}},
        {"alpha, 3 texels two apart", {{0u, 3u, 0x80u}, {2u, 3u, 0x80u}, {4u, 3u, 0x80u}}},
        {"red high bit, 3 consecutive texels",
         {{0u, 0u, 0x80u}, {1u, 0u, 0x80u}, {2u, 0u, 0x80u}}},
    };
    const uint32_t origins[] = {0u, 16u, 32u, 48u};
    for (const auto &p : patterns) {
        const uint32_t span = p.flips.back().texel + 1u;
        Rgba changed = base;
        uint64_t unchanged = 0u;
        std::string firstMiss;
        for (const uint32_t ty : origins) {
            for (const uint32_t tx : origins) {
                const uint64_t before =
                    dq8::gfx::gsTexturePackTileHash(base.data(), kTex, kTex, tx, ty);
                for (uint32_t start = 0u; start + span <= 256u; ++start) {
                    for (const Flip &f : p.flips)
                        changed[blockTexelOffset(kTex, tx, ty, start + f.texel) + f.byte] ^= f.mask;
                    const uint64_t after =
                        dq8::gfx::gsTexturePackTileHash(changed.data(), kTex, kTex, tx, ty);
                    for (const Flip &f : p.flips)
                        changed[blockTexelOffset(kTex, tx, ty, start + f.texel) + f.byte] ^= f.mask;
                    if (after == before) {
                        if (unchanged == 0u)
                            firstMiss = " first at block (" + std::to_string(tx) + "," +
                                        std::to_string(ty) + "), texel " + std::to_string(start);
                        ++unchanged;
                    }
                }
            }
        }
        expect(name, unchanged == 0u,
               std::string(p.label) + ": " + std::to_string(unchanged) +
                   " changes kept the hash;" + firstMiss);
    }

    // Random sets of 2 to 6 texels, each with one high bit flipped, in the block at
    // (16, 32). A set can cancel itself out; such a set is skipped.
    uint32_t state = 0x9e3779b9u;
    const auto next = [&state]() {
        state = state * 1664525u + 1013904223u;
        return state >> 8u;
    };
    const uint8_t masks[] = {0x80u, 0x40u, 0x01u};
    const uint64_t before = dq8::gfx::gsTexturePackTileHash(base.data(), kTex, kTex, 16u, 32u);
    uint64_t unchanged = 0u;
    for (uint32_t round = 0u; round < 2000u; ++round) {
        Rgba changed = base;
        const uint32_t count = 2u + next() % 5u;
        for (uint32_t i = 0u; i < count; ++i) {
            const uint32_t texel = next() % 256u;
            const uint32_t byte = next() % 4u;
            changed[blockTexelOffset(kTex, 16u, 32u, texel) + byte] ^= masks[next() % 3u];
        }
        if (changed == base)
            continue;
        if (dq8::gfx::gsTexturePackTileHash(changed.data(), kTex, kTex, 16u, 32u) == before)
            ++unchanged;
    }
    expectEq(name, "random high-bit changes that kept the hash", unchanged, 0u);
}

// ---------------------------------------------------------------------------
// regioes.txt

void testParserValid() {
    const char *name = "parser valid and invalid lines";
    const char *text = R"TXT(version 1
# pack for the terrain atlas
terrain 256 256 0 0 64 32 16 16 linear   # eight cells
terrain 256 256 0 32 16 16 16 16 nearest

bad 256 256 0 0 64 32 16 16
bad 256 256 0 0 60 32 16 16 linear
bad 256 256 0 0 48 32 32 16 linear
bad 256 256 240 0 32 16 16 16 linear
bad 256 256 0 0 64 32 16 16 smooth
bad 256 256 -16 0 16 16 16 16 linear
bad 256 256 0 0 99999999999 16 16 16 linear
../up 256 256 0 0 16 16 16 16 linear
bad 256 256 0 0 0 16 16 16 linear
bad 256 256 0 0 16 16 16 16 linear extra
bad 0 256 0 0 16 16 16 16 linear
)TXT";
    GsTexturePackIndex index;
    std::vector<std::string> warnings;
    std::string error;
    expect(name, index.parse(text, warnings, error), "parse refused a valid version line: " + error);

    const auto &cells = index.cells();
    expectEq(name, "cell count", cells.size(), 9u);
    expectEq(name, "warning count", warnings.size(), 11u);
    for (size_t i = 0u; i < warnings.size(); ++i) {
        const std::string tag = "line " + std::to_string(6u + i) + ":";
        expect(name, warnings[i].find(tag) != std::string::npos,
               "warning " + std::to_string(i) + " does not name " + tag + " -> " + warnings[i]);
    }
    if (cells.size() != 9u)
        return;

    expect(name, sameRect(cells[0].rect, {0u, 0u, 16u, 16u}) && cells[0].group == "terrain" &&
                     cells[0].filter == GsTexturePackFilter::Linear && cells[0].line == 3u &&
                     cells[0].textureWidth == 256u && cells[0].textureHeight == 256u,
           "first cell is not the top-left 16x16 of line 3");
    expect(name, sameRect(cells[7].rect, {48u, 16u, 64u, 32u}),
           "eighth cell is not the bottom-right 16x16 of line 3");
    expect(name, sameRect(cells[8].rect, {0u, 32u, 16u, 48u}) &&
                     cells[8].filter == GsTexturePackFilter::Nearest && cells[8].line == 4u,
           "ninth cell is not the nearest-filtered cell of line 4");
}

void testParserVersion() {
    const char *name = "version line";
    const std::string body = "terrain 256 256 0 0 16 16 16 16 linear\n";
    const struct {
        const char *label;
        std::string text;
        bool accepted;
        size_t cells;
    } cases[] = {
        {"version 2", "version 2\n" + body, false, 0u},
        {"empty file", "", false, 0u},
        {"no version line", body, false, 0u},
        {"version with spacing and a comment", "  version   1   # ok\r\n" + body, true, 1u},
        {"version after a UTF-8 BOM", "\xEF\xBB\xBFversion 1\n" + body, true, 1u},
    };
    for (const auto &c : cases) {
        GsTexturePackIndex index;
        std::vector<std::string> warnings;
        std::string error;
        const bool ok = index.parse(c.text, warnings, error);
        expect(name, ok == c.accepted, std::string(c.label) + ": accepted=" + (ok ? "yes" : "no"));
        expectEq(name, std::string(c.label) + " cells", index.cells().size(), c.cells);
        if (!ok)
            expect(name, !error.empty(), std::string(c.label) + ": no error text");
        expect(name, warnings.empty(), std::string(c.label) + ": unexpected warnings");
    }
}

// Texture side above 1024, region count above 4096, and numbers near 2^32. Each bad
// line is skipped with a warning that names it; the good line still loads.
void testParserLimits() {
    const char *name = "texture side and region count limits";
    const char *text = R"TXT(version 1
huge 65536 65536 0 0 65536 65536 16 16 linear
side 1025 16 0 0 16 16 16 16 linear
full 1024 1024 0 0 1024 1024 16 16 linear
extra 1024 1024 0 0 16 16 16 16 linear
near 4294967280 16 0 0 16 16 16 16 linear
near 1024 1024 4294967280 0 16 16 16 16 linear
near 1024 1024 0 0 4294967280 16 16 16 linear
near 1024 1024 0 0 4294967296 16 16 16 linear
near 1024 1024 0 0 16 16 4294967280 16 linear
)TXT";
    GsTexturePackIndex index;
    std::vector<std::string> warnings;
    std::string error;
    expect(name, index.parse(text, warnings, error), "parse refused a valid version line: " + error);

    // The full 1024x1024 grid of 16x16 cells is exactly the limit; "extra" then does not fit.
    expectEq(name, "cell count", index.cells().size(), 4096u);
    expectEq(name, "warning count", warnings.size(), 8u);
    const uint32_t badLines[] = {2u, 3u, 5u, 6u, 7u, 8u, 9u, 10u};
    for (size_t i = 0u; i < warnings.size() && i < 8u; ++i) {
        const std::string tag = "line " + std::to_string(badLines[i]) + ":";
        expect(name, warnings[i].find(tag) != std::string::npos,
               "warning " + std::to_string(i) + " does not name " + tag + " -> " + warnings[i]);
    }
    expect(name, index.cells().size() == 4096u && index.cells().front().line == 4u &&
                     index.cells().back().line == 4u,
           "the accepted cells are not all from line 4");
}

// Windows device names are refused as group names, in any case; names that only look
// similar are accepted.
void testParserReservedGroups() {
    const char *name = "reserved Windows device names";
    const char *text = R"TXT(version 1
CON 256 256 0 0 16 16 16 16 linear
nul 256 256 0 0 16 16 16 16 linear
Prn 256 256 0 0 16 16 16 16 linear
aux 256 256 0 0 16 16 16 16 linear
com1 256 256 0 0 16 16 16 16 linear
COM9 256 256 0 0 16 16 16 16 linear
lpt1 256 256 0 0 16 16 16 16 linear
LpT9 256 256 0 0 16 16 16 16 linear
com0 256 256 0 0 16 16 16 16 linear
lpt10 256 256 0 0 16 16 16 16 linear
com10 256 256 0 0 16 16 16 16 linear
conx 256 256 0 0 16 16 16 16 linear
console 256 256 0 0 16 16 16 16 linear
)TXT";
    GsTexturePackIndex index;
    std::vector<std::string> warnings;
    std::string error;
    expect(name, index.parse(text, warnings, error), "parse refused a valid version line: " + error);
    expectEq(name, "warning count", warnings.size(), 8u);
    for (const std::string &w : warnings)
        expect(name, w.find("reserved") != std::string::npos, "warning is not about a reserved name: " + w);

    expectEq(name, "cell count", index.cells().size(), 5u);
    const char *accepted[] = {"com0", "lpt10", "com10", "conx", "console"};
    for (size_t i = 0u; i < 5u && i < index.cells().size(); ++i)
        expect(name, index.cells()[i].group == accepted[i],
               std::string("accepted group ") + std::to_string(i) + " is " + index.cells()[i].group);
}

// The optional eleventh field, parcial, marks every cell of its line. Any other eleventh field,
// a twelfth field, or another case is refused with a warning that names the line.
void testParserPartial() {
    const char *name = "parcial mark";
    const char *text = R"TXT(version 1
plain 256 256 0 0 32 32 16 16 linear
mark 256 256 0 0 32 32 16 16 linear parcial
spaced 256 256 0 0 16 16 16 16 nearest   parcial   # a comment
bad 256 256 0 0 16 16 16 16 linear extra
bad 256 256 0 0 16 16 16 16 linear Parcial
bad 256 256 0 0 16 16 16 16 linear parcial extra
)TXT";
    GsTexturePackIndex index;
    std::vector<std::string> warnings;
    std::string error;
    expect(name, index.parse(text, warnings, error), "parse refused a valid version line: " + error);
    expectEq(name, "warning count", warnings.size(), 3u);
    for (size_t i = 0u; i < warnings.size() && i < 3u; ++i) {
        const std::string tag = "line " + std::to_string(5u + i) + ":";
        expect(name, warnings[i].find(tag) != std::string::npos,
               "warning " + std::to_string(i) + " does not name " + tag + " -> " + warnings[i]);
    }
    const auto &cells = index.cells();
    expectEq(name, "cell count", cells.size(), 9u);
    if (cells.size() != 9u)
        return;
    for (size_t i = 0u; i < 4u; ++i)
        expect(name, !cells[i].partial, "a cell of the unmarked line is partial: index " + std::to_string(i));
    for (size_t i = 4u; i < 9u; ++i)
        expect(name, cells[i].partial, "a cell of a marked line is not partial: index " + std::to_string(i));
    expect(name, cells[8].filter == GsTexturePackFilter::Nearest && cells[8].line == 4u &&
                     sameRect(cells[8].rect, {0u, 0u, 16u, 16u}),
           "the spaced line did not declare its cell");
}

// Cells need not be multiples of 16. Each line of the shipped regioes.txt is accepted with no
// warning and gives the cells it describes, and a 22 x 24 cell is found by lookup.
void testCellsNeedNotBeMultiplesOf16() {
    const char *name = "cells of any size";
    const char *text = R"TXT(version 1
moedas 256 256 80 68 16 40 16 20 linear
glifos 256 256 0 112 154 48 22 24 linear
glifos 256 256 0 160 242 96 22 24 linear
botoes 256 256 0 20 88 22 22 22 linear
offset 256 256 8 8 22 24 22 24 nearest
)TXT";
    GsTexturePackIndex index;
    std::vector<std::string> warnings;
    std::string error;
    expect(name, index.parse(text, warnings, error), "parse refused a valid version line: " + error);
    expectEq(name, "warning count", warnings.size(), 0u);
    expectEq(name, "cell count", index.cells().size(), 2u + 14u + 44u + 4u + 1u);
    const auto &cells = index.cells();
    if (cells.size() != 65u)
        return;

    expect(name, sameRect(cells[0].rect, {80u, 68u, 96u, 88u}) && cells[0].group == "moedas" &&
                     cells[0].line == 2u,
           "first moedas cell is not (80,68)-(96,88) of line 2");
    expect(name, sameRect(cells[2].rect, {0u, 112u, 22u, 136u}) && cells[2].group == "glifos" &&
                     cells[2].filter == GsTexturePackFilter::Linear && cells[2].line == 3u,
           "first glifos cell is not (0,112)-(22,136) of line 3");
    expect(name, sameRect(cells[15].rect, {132u, 136u, 154u, 160u}),
           "last glifos cell of line 3 is not (132,136)-(154,160)");
    expect(name, sameRect(cells[59].rect, {220u, 232u, 242u, 256u}) && cells[59].line == 4u,
           "last glifos cell of line 4 is not (220,232)-(242,256)");
    expect(name, sameRect(cells[63].rect, {66u, 20u, 88u, 42u}) && cells[63].group == "botoes",
           "last botoes cell is not (66,20)-(88,42)");
    expect(name, sameRect(cells[64].rect, {8u, 8u, 30u, 32u}) &&
                     cells[64].filter == GsTexturePackFilter::Nearest,
           "offset cell is not (8,8)-(30,32), nearest");

    const GsTexturePackCell *glyph = index.find(256u, 256u, {22u, 136u, 44u, 160u});
    expect(name, glyph && glyph->group == "glifos" && sameRect(glyph->rect, {22u, 136u, 44u, 160u}),
           "the 22 x 24 glyph cell at (22,136) was not found");
    expect(name, index.find(256u, 256u, {20u, 112u, 24u, 136u}) == nullptr,
           "a rect across two 22-texel cells matched");
}

// The texture bounds still apply to cells of any size. A cell that ends past an edge is refused
// with a warning that names its line; one that ends exactly on the edge is accepted.
void testOutsideTextureRefused() {
    const char *name = "rectangle outside the texture, any size";
    const char *text = R"TXT(version 1
past-right 256 256 250 0 22 22 22 22 linear
past-bottom 256 256 0 240 22 24 22 24 linear
on-edge 256 256 234 232 22 24 22 24 linear
past-small 100 100 90 0 22 22 22 22 linear
)TXT";
    GsTexturePackIndex index;
    std::vector<std::string> warnings;
    std::string error;
    expect(name, index.parse(text, warnings, error), "parse refused a valid version line: " + error);
    expectEq(name, "warning count", warnings.size(), 3u);
    const uint32_t badLines[] = {2u, 3u, 5u};
    for (size_t i = 0u; i < warnings.size() && i < 3u; ++i) {
        const std::string tag = "line " + std::to_string(badLines[i]) + ":";
        expect(name,
               warnings[i].find(tag) != std::string::npos &&
                   warnings[i].find("outside the texture") != std::string::npos,
               "warning " + std::to_string(i) + " does not name " + tag + " -> " + warnings[i]);
    }
    expectEq(name, "cell count", index.cells().size(), 1u);
    expect(name,
           index.cells().size() == 1u && sameRect(index.cells()[0].rect, {234u, 232u, 256u, 256u}) &&
               index.cells()[0].line == 4u,
           "the accepted cell is not (234,232)-(256,256) of line 4");
}

// A 22 x 24 cell has partial 16 x 16 blocks at its right and bottom edges. Its key is built from
// the four block hashes of the cell, each clipped to it: a texel in a partial block moves the key,
// and the same art at another place of a texture keeps it.
void testPartialTileKey() {
    const char *name = "region key with a partial tile";
    constexpr uint32_t kTex = 64u;
    constexpr uint32_t kW = 22u;
    constexpr uint32_t kH = 24u;
    const Rgba texture = makeArt(kTex, kTex, 29u);
    const Rgba art = crop(texture, kTex, {22u, 24u, 44u, 48u});
    const uint64_t key = keyOf(art, kW, kH);

    const uint64_t tiles[4] = {
        dq8::gfx::gsTexturePackTileHash(art.data(), kW, kH, 0u, 0u),
        dq8::gfx::gsTexturePackTileHash(art.data(), kW, kH, 16u, 0u),
        dq8::gfx::gsTexturePackTileHash(art.data(), kW, kH, 0u, 16u),
        dq8::gfx::gsTexturePackTileHash(art.data(), kW, kH, 16u, 16u),
    };
    expectEq(name, "key from the four block hashes",
             dq8::gfx::gsTexturePackRegionKeyFromTiles(kW, kH, tiles), key);

    // Texel (20, 20) lies in the partial block at the bottom right.
    Rgba changed = art;
    changed[(static_cast<size_t>(20u) * kW + 20u) * 4u + 1u] ^= 0x10u;
    expect(name, keyOf(changed, kW, kH) != key, "a texel in the partial block did not change the key");

    // The same 22 x 24 art at (10, 40) of a second texture keeps the key.
    Rgba moved = texture;
    for (uint32_t y = 0u; y < kH; ++y)
        std::memcpy(moved.data() + (static_cast<size_t>(40u + y) * kTex + 10u) * 4u,
                    art.data() + static_cast<size_t>(y) * kW * 4u, kW * 4u);
    const Rgba away = crop(moved, kTex, {10u, 40u, 32u, 64u});
    expect(name, away == art, "setup: the copy differs");
    expectEq(name, "key at another place", keyOf(away, kW, kH), key);
}

void testLoadFile() {
    const char *name = "load regioes.txt";
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path dir = fs::temp_directory_path(ec) / "dq8_texture_pack_tests";
    fs::create_directories(dir, ec);
    const fs::path file = dir / "regioes.txt";
    {
        std::ofstream out(file, std::ios::binary);
        out << "version 1\r\nterrain 256 256 0 0 16 16 16 16 linear\r\n";
    }

    GsTexturePackIndex index;
    std::vector<std::string> warnings;
    std::string error;
    const bool loaded = index.load(file, warnings, error);
    expect(name, loaded, "load refused a CRLF file: " + error);
    expectEq(name, "cells from CRLF file", index.cells().size(), 1u);
    expect(name, warnings.empty(), "unexpected warnings from CRLF file");

    GsTexturePackIndex missing;
    const bool missingLoaded = missing.load(dir / "missing.txt", warnings, error);
    expect(name, !missingLoaded, "a missing file loaded");
    expect(name, !error.empty(), "a missing file gave no error text");
    expectEq(name, "cells after missing file", missing.cells().size(), 0u);

    fs::remove_all(dir, ec);
}

// A folder whose name the ANSI code page cannot hold. load() must read it, and must
// report a missing file in that folder by returning false, not by throwing.
void testLoadNonAnsiPath() {
    const char *name = "load with a non-ANSI path";
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path base = fs::temp_directory_path(ec) / "dq8_texture_pack_tests_wide";
    // U+03C0 has no ANSI code page; path::string() cannot convert it.
    const fs::path dir = base / fs::path(L"pack_\u03c0");
    fs::create_directories(dir, ec);
    const fs::path file = dir / "regioes.txt";
    {
        std::ofstream out(file, std::ios::binary);
        out << "version 1\r\nterrain 256 256 0 0 16 16 16 16 linear\r\n";
    }

    try {
        GsTexturePackIndex index;
        std::vector<std::string> warnings;
        std::string error;
        expect(name, index.load(file, warnings, error),
               "load refused a readable non-ANSI path: " + error);
        expectEq(name, "cells from non-ANSI path", index.cells().size(), 1u);

        GsTexturePackIndex missing;
        expect(name, !missing.load(dir / "missing.txt", warnings, error),
               "a missing file in a non-ANSI folder loaded");
        expect(name, !error.empty(), "a missing file in a non-ANSI folder gave no error text");
    } catch (const std::exception &e) {
        fail(name, std::string("load threw: ") + e.what());
    }
    fs::remove_all(base, ec);
}

// ---------------------------------------------------------------------------
// Lookup

void testFind() {
    const char *name = "lookup";
    const char *text = R"TXT(version 1
terrain 256 256 0 0 64 32 16 16 linear
other 256 256 0 0 64 32 64 32 nearest
tall 512 256 0 0 16 16 16 16 linear
)TXT";
    GsTexturePackIndex index;
    std::vector<std::string> warnings;
    std::string error;
    expect(name, index.parse(text, warnings, error), "setup: " + error);
    expect(name, warnings.empty(), "setup: unexpected warnings");

    const auto both = index.candidates(256u, 256u, {16u, 0u, 32u, 16u});
    expectEq(name, "candidates inside two overlapping regions", both.size(), 2u);
    if (both.size() == 2u) {
        expect(name, both[0]->group == "terrain" && both[1]->group == "other",
               "candidates are not in file order");
    }

    const GsTexturePackCell *first = index.find(256u, 256u, {16u, 0u, 32u, 16u});
    expect(name, first && first->group == "terrain", "find did not return the first region");

    const GsTexturePackCell *byKey = index.find(
        256u, 256u, {16u, 0u, 32u, 16u},
        [](const GsTexturePackCell &cell) { return cell.group == "other"; });
    expect(name, byKey && byKey->group == "other", "accept did not pick the second region");

    const GsTexturePackCell *none = index.find(
        256u, 256u, {16u, 0u, 32u, 16u}, [](const GsTexturePackCell &) { return false; });
    expect(name, none == nullptr, "a rejecting accept still returned a region");

    const auto straddle = index.candidates(256u, 256u, {8u, 8u, 24u, 24u});
    expectEq(name, "rect straddling terrain cells", straddle.size(), 1u);
    expect(name, straddle.size() == 1u && straddle[0]->group == "other",
           "straddling rect should match only the 64x32 region");

    expect(name, index.find(256u, 256u, {56u, 24u, 72u, 40u}) == nullptr,
           "rect crossing the region edge matched");
    expect(name, index.find(256u, 256u, {300u, 0u, 310u, 16u}) == nullptr,
           "rect outside the texture matched");
    expect(name, index.find(256u, 256u, {0u, 0u, 0u, 0u}) == nullptr,
           "empty rect matched");
    expect(name, index.find(512u, 512u, {0u, 0u, 16u, 16u}) == nullptr,
           "texture of another size matched");

    const GsTexturePackCell *tall = index.find(512u, 256u, {0u, 0u, 16u, 16u});
    expect(name, tall && tall->group == "tall" && tall->textureWidth == 512u,
           "512x256 texture did not find its region");
}

// ---------------------------------------------------------------------------
// PNG size and alpha

void testScale() {
    const char *name = "png scale";
    expectEq(name, "16x16 at S=2", dq8::gfx::gsTexturePackScale(16u, 16u, 36u, 36u), 2u);
    expectEq(name, "16x16 at S=4", dq8::gfx::gsTexturePackScale(16u, 16u, 72u, 72u), 4u);
    expectEq(name, "16x16 at S=8", dq8::gfx::gsTexturePackScale(16u, 16u, 144u, 144u), 8u);
    expectEq(name, "32x16 at S=2", dq8::gfx::gsTexturePackScale(32u, 16u, 68u, 36u), 2u);
    expectEq(name, "mismatched axes", dq8::gfx::gsTexturePackScale(16u, 16u, 36u, 72u), 0u);
    expectEq(name, "size without border", dq8::gfx::gsTexturePackScale(16u, 16u, 40u, 40u), 0u);
    expectEq(name, "scale 3 is not allowed", dq8::gfx::gsTexturePackScale(16u, 16u, 54u, 54u), 0u);
    expectEq(name, "empty png", dq8::gfx::gsTexturePackScale(16u, 16u, 0u, 0u), 0u);
    expectEq(name, "empty region", dq8::gfx::gsTexturePackScale(0u, 16u, 36u, 36u), 0u);
    expectEq(name, "one short", dq8::gfx::gsTexturePackScale(16u, 16u, 143u, 144u), 0u);
}

void testAlpha() {
    const char *name = "alpha scale";
    expectEq(name, "0 -> 0", dq8::gfx::gsTexturePackAlphaFromPng(0u), 0u);
    expectEq(name, "1 -> 1", dq8::gfx::gsTexturePackAlphaFromPng(1u), 1u);
    expectEq(name, "127 -> 64", dq8::gfx::gsTexturePackAlphaFromPng(127u), 64u);
    expectEq(name, "128 -> 64", dq8::gfx::gsTexturePackAlphaFromPng(128u), 64u);
    expectEq(name, "254 -> 127", dq8::gfx::gsTexturePackAlphaFromPng(254u), 127u);
    expectEq(name, "255 -> 128 (opaque)", dq8::gfx::gsTexturePackAlphaFromPng(255u), 128u);

    // GS -> PNG -> GS must give the same value back for every GS alpha.
    for (uint32_t g = 0u; g <= 128u; ++g) {
        const auto p = static_cast<uint8_t>((g * 255u * 2u + 128u) / 256u);
        expectEq(name, "round trip of GS " + std::to_string(g),
                 dq8::gfx::gsTexturePackAlphaFromPng(p), g);
    }

    Rgba pixels = {1u, 2u, 3u, 0u, 4u, 5u, 6u, 128u, 7u, 8u, 9u, 255u};
    dq8::gfx::gsTexturePackAlphaFromPngRgba(pixels.data(), 3u);
    const Rgba expected = {1u, 2u, 3u, 0u, 4u, 5u, 6u, 64u, 7u, 8u, 9u, 128u};
    expect(name, pixels == expected, "in-place conversion changed colour or got alpha wrong");
}

// ---------------------------------------------------------------------------
// PNG header: the size an IHDR declares

void appendBigEndian(std::vector<uint8_t> &out, uint32_t value) {
    for (int shift = 24; shift >= 0; shift -= 8)
        out.push_back(static_cast<uint8_t>(value >> shift));
}

// The first 24 bytes of a PNG: the signature, an IHDR chunk of `length` bytes named `type`,
// then the width and the height.
std::vector<uint8_t> pngHeader(uint32_t width, uint32_t height, uint32_t length = 13u,
                               const char *type = "IHDR") {
    std::vector<uint8_t> bytes = {0x89u, 'P', 'N', 'G', '\r', '\n', 0x1au, '\n'};
    appendBigEndian(bytes, length);
    bytes.insert(bytes.end(), type, type + 4);
    appendBigEndian(bytes, width);
    appendBigEndian(bytes, height);
    return bytes;
}

bool readPngSize(const std::vector<uint8_t> &bytes, uint32_t &width, uint32_t &height) {
    return dq8::gfx::gsTexturePackPngSize(bytes.data(), bytes.size(), width, height);
}

void testPngHeader() {
    const char *name = "png header";
    uint32_t width = 0u;
    uint32_t height = 0u;
    expect(name, readPngSize(pngHeader(16u, 9u), width, height) && width == 16u && height == 9u,
           "a 16 x 9 header did not read as 16 x 9");
    expect(name, readPngSize(pngHeader(0x01020304u, 0x0a0b0c0du), width, height) &&
                     width == 0x01020304u && height == 0x0a0b0c0du,
           "the size is not read as big-endian");
    // The image after the header is not read: the size is the header's.
    std::vector<uint8_t> withImage = pngHeader(72u, 72u);
    withImage.insert(withImage.end(), 100u, 0xaau);
    expect(name, readPngSize(withImage, width, height) && width == 72u && height == 72u,
           "bytes after the header changed the size");

    std::vector<uint8_t> shortHeader = pngHeader(16u, 9u);
    shortHeader.pop_back();
    expect(name, !readPngSize(shortHeader, width, height), "a header of 23 bytes was read");
    std::vector<uint8_t> badSignature = pngHeader(16u, 9u);
    badSignature[0] = 0x88u;
    expect(name, !readPngSize(badSignature, width, height), "a bad signature was read");
    expect(name, !readPngSize(pngHeader(16u, 9u, 12u), width, height),
           "an IHDR of 12 bytes was read");
    expect(name, !readPngSize(pngHeader(16u, 9u, 13u, "IEND"), width, height),
           "a first chunk other than IHDR was read");
    expect(name, !readPngSize(pngHeader(0u, 9u), width, height), "a zero width was read");
    expect(name, !readPngSize(pngHeader(16u, 0u), width, height), "a zero height was read");
    expect(name, !dq8::gfx::gsTexturePackPngSize(nullptr, 24u, width, height),
           "a null pointer was read");
}

// ---------------------------------------------------------------------------
// Names and paths

void testNames() {
    const char *name = "key names and paths";
    expect(name, dq8::gfx::gsTexturePackKeyName(0x0123456789abcdefull) == "0123456789abcdef",
           "key name is not 16 lowercase hex digits");
    expect(name, dq8::gfx::gsTexturePackKeyName(0u) == "0000000000000000",
           "zero key is not padded");
    const auto path =
        dq8::gfx::gsTexturePackPngPath("pack", "terrain", 0x0123456789abcdefull);
    expect(name, path.generic_string() == "pack/terrain/0123456789abcdef.png",
           "png path is " + path.generic_string());
}

// ---------------------------------------------------------------------------
// The button-style variant folders

// Only the group mapas has a variant, and only in the Xbox and Nintendo styles.
void testVariantGroups() {
    const char *name = "button variant groups";
    using dq8::gfx::GsButtonIcons;
    using dq8::gfx::gsTexturePackVariantGroup;
    expect(name, gsTexturePackVariantGroup("mapas", GsButtonIcons::Xbox) == "mapas_xbox",
           "the Xbox variant of mapas is " + gsTexturePackVariantGroup("mapas", GsButtonIcons::Xbox));
    expect(name, gsTexturePackVariantGroup("mapas", GsButtonIcons::Nintendo) == "mapas_nintendo",
           "the Nintendo variant of mapas is " + gsTexturePackVariantGroup("mapas", GsButtonIcons::Nintendo));
    expect(name, gsTexturePackVariantGroup("mapas", GsButtonIcons::Original).empty(),
           "Original has a variant of mapas");
    expect(name, gsTexturePackVariantGroup("mapaicones", GsButtonIcons::Xbox).empty(),
           "mapaicones has a variant");
    expect(name, gsTexturePackVariantGroup("icones", GsButtonIcons::Nintendo).empty(),
           "icones has a variant");
    expect(name, gsTexturePackVariantGroup("mapas_xbox", GsButtonIcons::Xbox).empty(),
           "a variant folder has a variant");
}

// ---------------------------------------------------------------------------
// The built-in regions, used when a pack's folder has no regioes.txt

// They parse with no warnings: 4 retratos cells (2 x 2) and 36 more (6 x 6), 132 paineis cells,
// 64 icones cells (8 x 8) and one more (32 x 32), and 82 more from moedas (2), glifos (14 + 44),
// botoes (4), mapas (1), mapaicones (13) and marcador (4).
void testBuiltinRegions() {
    const char *name = "built-in regions";
    GsTexturePackIndex index;
    std::vector<std::string> warnings;
    std::string error;
    expect(name, index.parse(dq8::gfx::kTexturePackBuiltinRegions, warnings, error),
           "the built-in regions were refused: " + error);
    expect(name, warnings.empty(), "the built-in regions gave a warning");
    expectEq(name, "built-in cells", index.cells().size(), 319u);
}

// The built-in regions are the copy of tools/hdtex/regioes.txt that the upscaler writes. With
// that file's path given (argv[1] from the build's test command), its text must equal the
// built-in one once the carriage returns are dropped.
void testBuiltinRegionsMatchFile(const char *path) {
    const char *name = "built-in regions match tools/hdtex/regioes.txt";
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        fail(name, std::string("cannot open ") + path);
        return;
    }
    std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    text.erase(std::remove(text.begin(), text.end(), '\r'), text.end());
    expect(name, text == std::string(dq8::gfx::kTexturePackBuiltinRegions),
           "the built-in regions differ from the file");
}

} // namespace

int main(int argc, char **argv) {
    testFixedKeys();
    testSameArtElsewhere();
    testEveryTexelChangesKey();
    testNeighbourDoesNotChangeKey();
    testClippedTileEqualsBlock();
    testHighBitPatterns();
    testParserValid();
    testParserVersion();
    testParserLimits();
    testParserReservedGroups();
    testParserPartial();
    testCellsNeedNotBeMultiplesOf16();
    testOutsideTextureRefused();
    testPartialTileKey();
    testLoadFile();
    testLoadNonAnsiPath();
    testFind();
    testScale();
    testPngHeader();
    testAlpha();
    testNames();
    testVariantGroups();
    testBuiltinRegions();
    if (argc > 1)
        testBuiltinRegionsMatchFile(argv[1]);
    else
        std::printf("texture-pack: no regioes.txt path given, the built-in regions are not compared\n");

    if (g_failures != 0) {
        std::printf("texture-pack: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("texture-pack: all cases passed\n");
    return 0;
}
