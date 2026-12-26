#include "gfx/gs/gs_hd_hud.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "gfx/gs/gs_hd_font.h"

namespace dq8::gfx {

namespace {

constexpr uint32_t kAtlas = kHdHudAtlasSize;
constexpr uint32_t kScale = kHdHudScale;
constexpr uint32_t kOut = kHdHudOutSize;
constexpr double kOpaqueIn = double(kHdHudAlphaOpaqueIn);
constexpr double kAlphaMax = double(kHdHudAlphaMax);
// A texel is solid when its alpha reaches half the opaque level. Colour modes
// and the shadow search use solid texels only, so faint antialias is ignored.
constexpr uint8_t kSolidAlpha = 64u;
// Range of the shadow offset searched, in atlas texels, each axis.
constexpr int kShadowMin = -1;
constexpr int kShadowMax = 3;

// The declared cells. Positions are read off the atlas; the ink boxes inside
// them are measured again at run time, so only the cell rectangles live here.
//
// Menu: the dark digits are 8 x 18 at x = 160 + 8k, the bright digits 10 x 14 at
// x = 156 + 10k, with the digit k at that position (checked against the outline
// holes and the rendered row). The labels are 18 x 18. The E at (246, 96) is not
// declared and stays original.
constexpr HdHudCell kMenuCells[] = {
    {160, 142, 8, 18, "0", HdHudLayers::Single},
    {168, 142, 8, 18, "1", HdHudLayers::Single},
    {176, 142, 8, 18, "2", HdHudLayers::Single},
    {184, 142, 8, 18, "3", HdHudLayers::Single},
    {192, 142, 8, 18, "4", HdHudLayers::Single},
    {200, 142, 8, 18, "5", HdHudLayers::Single},
    {208, 142, 8, 18, "6", HdHudLayers::Single},
    {216, 142, 8, 18, "7", HdHudLayers::Single},
    {224, 142, 8, 18, "8", HdHudLayers::Single},
    {232, 142, 8, 18, "9", HdHudLayers::Single},
    {240, 142, 8, 18, "/", HdHudLayers::Single},
    {156, 128, 10, 14, "0", HdHudLayers::Outline},
    {166, 128, 10, 14, "1", HdHudLayers::Outline},
    {176, 128, 10, 14, "2", HdHudLayers::Outline},
    {186, 128, 10, 14, "3", HdHudLayers::Outline},
    {196, 128, 10, 14, "4", HdHudLayers::Outline},
    {206, 128, 10, 14, "5", HdHudLayers::Outline},
    {216, 128, 10, 14, "6", HdHudLayers::Outline},
    {226, 128, 10, 14, "7", HdHudLayers::Outline},
    {236, 128, 10, 14, "8", HdHudLayers::Outline},
    {246, 128, 10, 14, "9", HdHudLayers::Outline},
    {192, 96, 18, 18, "HP", HdHudLayers::Single},
    {210, 96, 18, 18, "MP", HdHudLayers::Single},
    {228, 96, 18, 18, "Lv:", HdHudLayers::Single},
};

// Text18: the digits are 18 rows tall, in two rows, and the words 16 rows tall.
// Each cell is the measured total box of its ink (shadow included).
constexpr HdHudCell kText18Cells[] = {
    {3, 69, 12, 18, "0", HdHudLayers::Shadow},
    {21, 69, 6, 18, "1", HdHudLayers::Shadow},
    {35, 69, 11, 18, "2", HdHudLayers::Shadow},
    {50, 69, 13, 18, "3", HdHudLayers::Shadow},
    {66, 69, 13, 18, "4", HdHudLayers::Shadow},
    {3, 89, 11, 18, "5", HdHudLayers::Shadow},
    {19, 89, 12, 18, "6", HdHudLayers::Shadow},
    {35, 89, 11, 18, "7", HdHudLayers::Shadow},
    {50, 89, 12, 18, "8", HdHudLayers::Shadow},
    {66, 89, 12, 18, "9", HdHudLayers::Shadow},
    {2, 109, 22, 16, "HP", HdHudLayers::Shadow},
    {27, 109, 23, 16, "MP", HdHudLayers::Shadow},
    {54, 109, 22, 16, "Ex:", HdHudLayers::Shadow},
    {80, 109, 22, 16, "Lv:", HdHudLayers::Shadow},
};

// Regions a set never replaces. Menu: everything above the text rows (window
// frames, paper and item art) and the E label. Text18: the button icons in the
// top 43 rows, both coins and the small icon beside them, the brown window and
// the cursor and blue window on the right.
constexpr HdHudRect kMenuReserved[] = {
    {0, 0, 256, 96},
    {246, 96, 10, 18},
};

constexpr HdHudRect kText18Reserved[] = {
    {0, 0, 256, 43},
    {81, 69, 14, 18},
    {81, 89, 14, 18},
    {95, 66, 5, 24},
    {15, 125, 96, 115},
    {128, 125, 128, 131},
};

// Titles: the pre-drawn item and menu text, in a 256 x 512 atlas. Each cell is one
// ink colour (Single), measured from its own texels, so the red of "Cannot be
// equipped" stays red. The titles are 98 x 30 and the words and phrases 18 tall;
// the text rows run from y 146 in steps of 18, and the phrases are on the rows
// from y 254 in columns x 0 and x 128 that carry text. Attack and Defence are
// drawn 40 and 50 wide. No cell's edge cuts ink. The rows at y 218 and 236
// (Required, Strength, Resilience, Agility, Wisdom) are not declared.
constexpr HdHudCell kTitlesCells[] = {
    {60, 128, 98, 30, "Items", HdHudLayers::Single},
    {158, 128, 98, 30, "Buy", HdHudLayers::Single},
    {60, 158, 98, 30, "Magic", HdHudLayers::Single},
    {158, 158, 98, 30, "Misc.", HdHudLayers::Single},
    {60, 188, 98, 30, "Attributes", HdHudLayers::Single},
    {158, 188, 98, 30, "Sell", HdHudLayers::Single},
    {158, 254, 98, 30, "Battle Log", HdHudLayers::Single},
    {158, 284, 98, 30, "Exchange", HdHudLayers::Single},
    {0, 146, 60, 18, "item", HdHudLayers::Single},
    {0, 164, 60, 18, "items", HdHudLayers::Single},
    {0, 182, 40, 18, "Attack", HdHudLayers::Single},
    {0, 200, 50, 18, "Defence", HdHudLayers::Single},
    {0, 254, 128, 18, "Cannot be equipped", HdHudLayers::Single},
    {0, 272, 128, 18, "Can only be used once", HdHudLayers::Single},
    {0, 290, 128, 18, "Use during battle", HdHudLayers::Single},
    {0, 308, 128, 18, "Use when necessary", HdHudLayers::Single},
    {0, 326, 128, 18, "Use in the alchemy pot", HdHudLayers::Single},
    {0, 344, 128, 18, "Don't equip", HdHudLayers::Single},
    {0, 362, 128, 18, "Not in possession", HdHudLayers::Single},
    {128, 326, 128, 18, "Alchemy Pot", HdHudLayers::Single},
    {128, 344, 128, 18, "Order by Type", HdHudLayers::Single},
    {128, 362, 128, 18, "Description", HdHudLayers::Single},
};

// Titles: the panels above the text rows, and the other textures from y 384 down.
constexpr HdHudRect kTitlesReserved[] = {
    {0, 0, 256, 128},
    {0, 384, 256, 128},
};

HdHudRect rectOf(const HdHudCell &c) {
    return HdHudRect{c.x, c.y, c.w, c.h};
}

// The atlas is the size its set takes: 256 wide, hdHudAtlasHeight tall.
bool sourceFits(const HdHudSource &s, HdHudSet set) {
    const uint32_t h = hdHudAtlasHeight(set);
    return s.width == kAtlas && s.height == h &&
           s.rgba.size() >= size_t(kAtlas) * h * 4u;
}

bool inAtlas(const HdHudSource &s, int x, int y) {
    return x >= 0 && y >= 0 && x < int(s.width) && y < int(s.height);
}

const uint8_t *texelAt(const HdHudSource &s, uint32_t x, uint32_t y) {
    return s.rgba.data() + (size_t(y) * kAtlas + x) * 4u;
}

uint8_t alphaAt(const HdHudSource &s, uint32_t x, uint32_t y) {
    return texelAt(s, x, y)[3];
}

HdHudRgb rgbAt(const HdHudSource &s, uint32_t x, uint32_t y) {
    const uint8_t *t = texelAt(s, x, y);
    return HdHudRgb{t[0], t[1], t[2]};
}

int lumaOf(HdHudRgb c) {
    return (c.r * 3 + c.g * 6 + c.b) / 10;
}

bool brightAt(const HdHudSource &s, uint32_t x, uint32_t y) {
    return lumaOf(rgbAt(s, x, y)) >= kHdHudBrightLuma;
}

bool solidAt(const HdHudSource &s, int x, int y) {
    return inAtlas(s, x, y) && alphaAt(s, uint32_t(x), uint32_t(y)) >= kSolidAlpha;
}

uint32_t packRgb(HdHudRgb c) {
    return (uint32_t(c.r) << 16) | (uint32_t(c.g) << 8) | uint32_t(c.b);
}

HdHudRgb unpackRgb(uint32_t v) {
    return HdHudRgb{uint8_t(v >> 16), uint8_t(v >> 8), uint8_t(v)};
}

// Continuous edges of one axis from the largest coverage of each line. The
// first and last lines with coverage give the edges; a partly covered line
// moves its edge inward by the uncovered share. A single line is centred on
// its coverage.
bool edgesOf(const std::vector<double> &p, double &lo, double &hi) {
    int first = -1;
    int last = -1;
    for (int i = 0; i < int(p.size()); ++i) {
        if (p[size_t(i)] > 0.0) {
            if (first < 0)
                first = i;
            last = i;
        }
    }
    if (first < 0)
        return false;
    if (first == last) {
        const double c = p[size_t(first)];
        lo = first + (1.0 - c) / 2.0;
        hi = first + (1.0 + c) / 2.0;
    } else {
        lo = first + (1.0 - p[size_t(first)]);
        hi = last + p[size_t(last)];
    }
    return true;
}

// The ink box of the texels of a rectangle that pass keep. Coverage is alpha
// over the opaque level, so antialias texels move the edges by a fraction.
template <typename Keep>
HdHudBox boxOf(const HdHudSource &s, const HdHudRect &r, Keep keep) {
    std::vector<double> col(r.w, 0.0);
    std::vector<double> row(r.h, 0.0);
    for (uint32_t j = 0; j < r.h; ++j) {
        for (uint32_t i = 0; i < r.w; ++i) {
            const uint32_t x = r.x + i;
            const uint32_t y = r.y + j;
            const uint8_t a = alphaAt(s, x, y);
            if (a == 0u || !keep(x, y))
                continue;
            const double c = std::min(1.0, double(a) / kOpaqueIn);
            col[i] = std::max(col[i], c);
            row[j] = std::max(row[j], c);
        }
    }
    HdHudBox b;
    double l = 0.0, h = 0.0, t = 0.0, bt = 0.0;
    if (!edgesOf(col, l, h) || !edgesOf(row, t, bt))
        return b;
    b.present = true;
    b.left = r.x + l;
    b.right = r.x + h;
    b.top = r.y + t;
    b.bottom = r.y + bt;
    return b;
}

// Adds the colours of the solid texels that pass keep to counts.
template <typename Keep>
void countColours(const HdHudSource &s, const HdHudRect &r, Keep keep,
                  std::map<uint32_t, int> &counts) {
    for (uint32_t j = 0; j < r.h; ++j)
        for (uint32_t i = 0; i < r.w; ++i) {
            const uint32_t x = r.x + i;
            const uint32_t y = r.y + j;
            if (alphaAt(s, x, y) < kSolidAlpha || !keep(x, y))
                continue;
            ++counts[packRgb(rgbAt(s, x, y))];
        }
}

// The most common colour; a tie goes to the lower value.
bool modeOf(const std::map<uint32_t, int> &counts, HdHudRgb &out) {
    if (counts.empty())
        return false;
    auto best = counts.begin();
    for (auto it = counts.begin(); it != counts.end(); ++it)
        if (it->second > best->second)
            best = it;
    out = unpackRgb(best->first);
    return true;
}

template <typename Keep>
bool modeOfRect(const HdHudSource &s, const HdHudRect &r, Keep keep,
                HdHudRgb &out) {
    std::map<uint32_t, int> counts;
    countColours(s, r, keep, counts);
    return modeOf(counts, out);
}

// Alpha from the game's scale (0x7F opaque) to the output's (0x80 opaque).
uint8_t mapAlpha(uint8_t a) {
    const uint32_t v = (uint32_t(a) * kHdHudAlphaMax + kHdHudAlphaOpaqueIn / 2u) /
                       kHdHudAlphaOpaqueIn;
    return uint8_t(std::min<uint32_t>(kHdHudAlphaMax, v));
}

// The dark layer of an Outline cell: each output texel takes the coverage of
// the bright texels around it, weighted by a disc of radius grow (output
// texels) with a half-texel soft edge. out holds 0 to 1 per output texel.
void dilateMask(const std::vector<uint8_t> &mask, uint32_t cw, uint32_t ch,
                double grow, std::vector<double> &out) {
    const double reach = grow + 0.5;
    const int k = int(std::ceil(reach));
    const int side = 2 * k + 1;
    std::vector<double> weight(size_t(side) * side, 0.0);
    for (int dy = -k; dy <= k; ++dy)
        for (int dx = -k; dx <= k; ++dx) {
            const double d = std::sqrt(double(dx * dx + dy * dy));
            weight[size_t(dy + k) * side + size_t(dx + k)] =
                std::clamp(reach - d, 0.0, 1.0);
        }
    for (uint32_t y = 0; y < ch; ++y)
        for (uint32_t x = 0; x < cw; ++x) {
            const double b = mask[size_t(y) * cw + x] / 255.0;
            if (b <= 0.0)
                continue;
            for (int dy = -k; dy <= k; ++dy)
                for (int dx = -k; dx <= k; ++dx) {
                    const int px = int(x) + dx;
                    const int py = int(y) + dy;
                    if (px < 0 || py < 0 || px >= int(cw) || py >= int(ch))
                        continue;
                    const double w =
                        weight[size_t(dy + k) * side + size_t(dx + k)];
                    double &v = out[size_t(py) * cw + size_t(px)];
                    v = std::max(v, b * w);
                }
        }
}

// Draws one cell into a cell-sized RGBA buffer, cw by ch output texels. The
// outer texel ring stays transparent. Returns false when the cell cannot be
// drawn; the caller then keeps the original.
bool drawCell(const HdHudCell &c, const HdHudCellMeasure &m, double outlineRadius,
              std::span<const uint8_t> font, std::vector<uint8_t> &out) {
    const uint32_t cw = c.w * kScale;
    const uint32_t ch = c.h * kScale;
    if (cw < 3u || ch < 3u)
        return false;
    const double ox = c.x;
    const double oy = c.y;
    const double maxX = cw - 1.0;
    const double maxY = ch - 1.0;

    const bool layered = m.layered && c.layers != HdHudLayers::Single;
    // Outline: the dark layer reaches grow output texels past the bright glyph,
    // so the glyph is kept that far inside the frame and the outline's faint
    // edge ends inside the transparent outer ring.
    const bool outline = layered && c.layers == HdHudLayers::Outline;
    const double grow = outline ? outlineRadius * kScale : 0.0;

    // A box in atlas texels, moved into the cell's output frame and limited to
    // its inside: one output texel in from each edge, and inset more.
    auto frameBox = [&](const HdHudBox &b, double inset, double &l, double &t,
                        double &r, double &bt) {
        l = std::max(1.0 + inset, (b.left - ox) * kScale);
        t = std::max(1.0 + inset, (b.top - oy) * kScale);
        r = std::min(maxX - inset, (b.right - ox) * kScale);
        bt = std::min(maxY - inset, (b.bottom - oy) * kScale);
        return r > l && bt > t;
    };

    std::u32string text;
    for (const char *p = c.text; *p != '\0'; ++p)
        text.push_back(char32_t(static_cast<unsigned char>(*p)));

    double l = 0.0, t = 0.0, r = 0.0, bt = 0.0;
    if (!frameBox(layered ? m.light : m.total, grow, l, t, r, bt))
        return false;
    const HdFontTextMask bright =
        hdFontTextMask(font, text, l, t, r, bt, cw, ch);
    if (!bright.ok)
        return false;

    // The dark layer's coverage per output texel, 0 to 1.
    const bool drawDark = layered && m.hasDark;
    std::vector<double> darkCov(size_t(cw) * ch, 0.0);
    if (outline && drawDark) {
        dilateMask(bright.alpha, cw, ch, grow, darkCov);
    } else if (drawDark) {
        // Shadow: the glyph moved by the offset (m.dark already holds the
        // shifted box).
        double dl = 0.0, dt = 0.0, dr = 0.0, db = 0.0;
        if (!frameBox(m.dark, 0.0, dl, dt, dr, db))
            return false;
        const HdFontTextMask dark =
            hdFontTextMask(font, text, dl, dt, dr, db, cw, ch);
        if (!dark.ok)
            return false;
        for (size_t p = 0; p < darkCov.size(); ++p)
            darkCov[p] = dark.alpha[p] / 255.0;
    }

    out.assign(size_t(cw) * ch * 4u, 0u);
    for (uint32_t y = 1u; y + 1u < ch; ++y) {
        for (uint32_t x = 1u; x + 1u < cw; ++x) {
            const size_t p = size_t(y) * cw + x;
            const double al = bright.alpha[p] * kAlphaMax / 255.0;
            const double ad = darkCov[p] * kAlphaMax;
            if (al <= 0.0 && ad <= 0.0)
                continue;
            const double keepDark = 1.0 - al / kAlphaMax;
            const double a = al + ad * keepDark;
            if (a <= 0.0)
                continue;
            const HdHudRgb cl = m.ink;
            const HdHudRgb cd = m.darkColour;
            const double fl = al;
            const double fd = ad * keepDark;
            const auto mixed = [&](uint8_t lc, uint8_t dc) {
                return uint8_t(std::clamp(
                    std::lround((lc * fl + dc * fd) / a), long(0), long(255)));
            };
            uint8_t *dst = &out[p * 4u];
            dst[0] = mixed(cl.r, cd.r);
            dst[1] = mixed(cl.g, cd.g);
            dst[2] = mixed(cl.b, cd.b);
            dst[3] = uint8_t(std::clamp(std::lround(a), long(0), long(kAlphaMax)));
        }
    }
    return true;
}

// Gives every transparent texel the colour of its nearest visible texel, so
// filtering at an edge does not pick up a dark halo. The region is the whole
// w x h output when inside is null, else the texels set in inside.
void bleedColour(std::vector<uint8_t> &rgba, uint32_t w, uint32_t h,
                 const std::vector<uint8_t> *inside) {
    const size_t n = size_t(w) * h;
    const auto allowed = [inside](size_t p) {
        return inside == nullptr || (*inside)[p] != 0u;
    };
    std::vector<uint8_t> seen(n, 0u);
    std::vector<uint32_t> queue;
    queue.reserve(n);
    for (size_t p = 0; p < n; ++p)
        if (rgba[p * 4u + 3u] != 0u && allowed(p)) {
            seen[p] = 1u;
            queue.push_back(uint32_t(p));
        }
    for (size_t head = 0; head < queue.size(); ++head) {
        const size_t p = queue[head];
        const size_t x = p % w;
        const size_t y = p / w;
        const auto visit = [&](size_t q) {
            if (seen[q] != 0u || !allowed(q))
                return;
            seen[q] = 1u;
            for (size_t k = 0; k < 3; ++k)
                rgba[q * 4u + k] = rgba[p * 4u + k];
            queue.push_back(uint32_t(q));
        };
        if (x > 0u)
            visit(p - 1u);
        if (x + 1u < w)
            visit(p + 1u);
        if (y > 0u)
            visit(p - w);
        if (y + 1u < h)
            visit(p + w);
    }
}

} // namespace

HdHudMeasure hdHudMeasure(HdHudSet set, const HdHudSource &atlas) {
    HdHudMeasure out;
    if (!sourceFits(atlas, set))
        return out;
    const auto cells = hdHudCells(set);
    out.cells.resize(cells.size());
    const auto anyTexel = [](uint32_t, uint32_t) { return true; };
    const auto brightTexel = [&atlas](uint32_t x, uint32_t y) {
        return brightAt(atlas, x, y);
    };
    const auto darkTexel = [&atlas](uint32_t x, uint32_t y) {
        return !brightAt(atlas, x, y);
    };

    // Boxes and colours of each cell. A cell with no bright or no dark texel
    // is drawn as a single layer.
    for (size_t i = 0; i < cells.size(); ++i) {
        const HdHudRect r = rectOf(cells[i]);
        HdHudCellMeasure &m = out.cells[i];
        m.total = boxOf(atlas, r, anyTexel);
        m.light = m.total;
        m.dark = m.total;
        modeOfRect(atlas, r, anyTexel, m.ink);
        if (cells[i].layers == HdHudLayers::Single)
            continue;
        const HdHudBox light = boxOf(atlas, r, brightTexel);
        HdHudRgb dark{};
        if (!light.present || !modeOfRect(atlas, r, darkTexel, dark))
            continue;
        m.layered = true;
        m.hasDark = true;
        m.light = light;
        m.darkColour = dark;
    }

    // The shadow offset of the set: the dark texels of the Shadow cells, as
    // the bright texels shifted by (dx, dy). The best count wins.
    bool anyShadow = false;
    for (size_t i = 0; i < cells.size(); ++i)
        anyShadow = anyShadow || (cells[i].layers == HdHudLayers::Shadow &&
                                  out.cells[i].layered);
    long long best = -1;
    for (int dy = kShadowMin; dy <= kShadowMax && anyShadow; ++dy) {
        for (int dx = kShadowMin; dx <= kShadowMax; ++dx) {
            long long n = 0;
            for (size_t i = 0; i < cells.size(); ++i) {
                if (cells[i].layers != HdHudLayers::Shadow ||
                    !out.cells[i].layered)
                    continue;
                const HdHudRect r = rectOf(cells[i]);
                for (uint32_t j = 0; j < r.h; ++j)
                    for (uint32_t k = 0; k < r.w; ++k) {
                        const uint32_t x = r.x + k;
                        const uint32_t y = r.y + j;
                        if (!solidAt(atlas, int(x), int(y)) ||
                            brightAt(atlas, x, y))
                            continue;
                        const int bx = int(x) - dx;
                        const int by = int(y) - dy;
                        if (solidAt(atlas, bx, by) &&
                            brightAt(atlas, uint32_t(bx), uint32_t(by)))
                            ++n;
                    }
            }
            if (n > best) {
                best = n;
                out.shadowDx = dx;
                out.shadowDy = dy;
            }
        }
    }
    for (size_t i = 0; i < cells.size(); ++i) {
        HdHudCellMeasure &m = out.cells[i];
        if (cells[i].layers != HdHudLayers::Shadow || !m.layered)
            continue;
        m.dark = m.light;
        m.dark.left += out.shadowDx;
        m.dark.right += out.shadowDx;
        m.dark.top += out.shadowDy;
        m.dark.bottom += out.shadowDy;
    }

    // One bright colour for the set: the mode of the solid bright texels of its
    // layered cells. Every layered cell is drawn in it.
    std::map<uint32_t, int> brightCounts;
    for (size_t i = 0; i < cells.size(); ++i)
        if (out.cells[i].layered)
            countColours(atlas, rectOf(cells[i]), brightTexel, brightCounts);
    HdHudRgb setBright{};
    if (modeOf(brightCounts, setBright))
        for (HdHudCellMeasure &m : out.cells)
            if (m.layered)
                m.ink = setBright;

    // The outline's reach: the mean margin between the light and total boxes of
    // the set's Outline cells, one value for the whole set.
    double margins = 0.0;
    int sides = 0;
    for (size_t i = 0; i < cells.size(); ++i) {
        const HdHudCellMeasure &m = out.cells[i];
        if (cells[i].layers != HdHudLayers::Outline || !m.layered)
            continue;
        margins += (m.light.left - m.total.left) +
                   (m.total.right - m.light.right) +
                   (m.light.top - m.total.top) +
                   (m.total.bottom - m.light.bottom);
        sides += 4;
    }
    if (sides > 0)
        out.outlineRadius = std::clamp(margins / sides, 0.0, 2.0);
    out.ok = true;
    return out;
}

HdHudResult hdHudUpscale(HdHudSet set, const HdHudSource &atlas,
                         std::span<const uint8_t> font) {
    HdHudResult result;
    if (!sourceFits(atlas, set)) {
        result.status = HdHudStatus::BadSource;
        return result;
    }
    if (!hdFontUsable(font)) {
        result.status = HdHudStatus::NoFont;
        return result;
    }
    const HdHudMeasure meas = hdHudMeasure(set, atlas);
    const auto cells = hdHudCells(set);
    const uint32_t outH = hdHudAtlasHeight(set) * kScale;

    result.width = kOut;
    result.height = outH;
    result.rgba.assign(size_t(kOut) * outH * 4u, 0u);
    // The whole atlas, enlarged by nearest neighbour; cells overwrite theirs.
    for (uint32_t y = 0; y < outH; ++y)
        for (uint32_t x = 0; x < kOut; ++x) {
            const uint8_t *src = texelAt(atlas, x / kScale, y / kScale);
            uint8_t *dst = &result.rgba[(size_t(y) * kOut + x) * 4u];
            dst[0] = src[0];
            dst[1] = src[1];
            dst[2] = src[2];
            dst[3] = mapAlpha(src[3]);
        }

    result.cells.assign(cells.size(), HdHudCellSource::Original);
    std::vector<uint8_t> cellRgba;
    for (size_t i = 0; i < cells.size(); ++i) {
        if (!drawCell(cells[i], meas.cells[i], meas.outlineRadius, font, cellRgba))
            continue;
        const uint32_t cw = cells[i].w * kScale;
        const uint32_t ch = cells[i].h * kScale;
        for (uint32_t y = 0; y < ch; ++y) {
            const size_t dst =
                (size_t(cells[i].y * kScale + y) * kOut + cells[i].x * kScale) * 4u;
            std::copy_n(cellRgba.begin() + size_t(y) * cw * 4u, size_t(cw) * 4u,
                        result.rgba.begin() + dst);
        }
        result.cells[i] = HdHudCellSource::Font;
    }
    // Menu and Text18 bleed over the whole output. Titles bleeds only inside its
    // cells, since the rest of its atlas is other textures.
    std::vector<uint8_t> inside;
    if (set == HdHudSet::Titles) {
        inside.assign(size_t(kOut) * outH, 0u);
        for (const HdHudCell &c : cells)
            for (uint32_t y = c.y * kScale; y < (c.y + c.h) * kScale; ++y)
                std::fill_n(inside.begin() + size_t(y) * kOut + c.x * kScale,
                            size_t(c.w) * kScale, uint8_t(1u));
    }
    bleedColour(result.rgba, kOut, outH, set == HdHudSet::Titles ? &inside : nullptr);
    result.status = HdHudStatus::Ok;
    return result;
}

uint32_t hdHudAtlasHeight(HdHudSet set) {
    return set == HdHudSet::Titles ? kHdHudTitlesAtlasHeight : kHdHudAtlasSize;
}

std::span<const HdHudCell> hdHudCells(HdHudSet set) {
    if (set == HdHudSet::Menu)
        return kMenuCells;
    if (set == HdHudSet::Titles)
        return kTitlesCells;
    return kText18Cells;
}

std::span<const HdHudRect> hdHudReserved(HdHudSet set) {
    if (set == HdHudSet::Menu)
        return kMenuReserved;
    if (set == HdHudSet::Titles)
        return kTitlesReserved;
    return kText18Reserved;
}

bool hdHudRectInsideCell(HdHudSet set, uint32_t minU, uint32_t maxU,
                         uint32_t minV, uint32_t maxV) {
    if (minU > maxU || minV > maxV || maxU >= kAtlas ||
        maxV >= hdHudAtlasHeight(set))
        return false;
    for (const HdHudRect &r : hdHudReserved(set)) {
        const bool overlap = minU < r.x + r.w && maxU >= r.x && minV < r.y + r.h &&
                             maxV >= r.y;
        if (overlap)
            return false;
    }
    for (const HdHudCell &c : hdHudCells(set)) {
        if (minU >= c.x && maxU < c.x + c.w && minV >= c.y && maxV < c.y + c.h)
            return true;
    }
    return false;
}

uint64_t hdHudSetHash(HdHudSet set, const HdHudSource &atlas) {
    if (!sourceFits(atlas, set))
        return 0u;
    uint64_t h = 1469598103934665603ull;
    const auto mix = [&h](uint8_t v) {
        h ^= v;
        h *= 1099511628211ull;
    };
    const auto mix32 = [&mix](uint32_t v) {
        for (int k = 0; k < 4; ++k)
            mix(uint8_t(v >> (8 * k)));
    };
    for (const HdHudCell &c : hdHudCells(set)) {
        mix32(c.x);
        mix32(c.y);
        mix32(c.w);
        mix32(c.h);
        for (uint32_t y = c.y; y < c.y + c.h; ++y)
            for (uint32_t x = c.x; x < c.x + c.w; ++x) {
                const uint8_t *t = texelAt(atlas, x, y);
                for (int k = 0; k < 4; ++k)
                    mix(t[k]);
            }
    }
    return h;
}

std::optional<HdHudSet> hdHudRecognise(const HdHudSource &atlas) {
    for (const HdHudKnownHash &k : kHdHudKnownHashes) {
        // Only the sets of the atlas's own height can match it.
        if (atlas.height != hdHudAtlasHeight(k.set))
            continue;
        const uint64_t h = hdHudSetHash(k.set, atlas);
        if (h != 0u && h == k.hash)
            return k.set;
    }
    return std::nullopt;
}

HdHudFontFile hdHudLoadFont() {
    HdHudFontFile file;
    const char *root = std::getenv("SystemRoot");
    const std::string fonts =
        std::string(root && *root ? root : "C:\\Windows") + "\\Fonts\\";
    // A file is kept only if it is a usable font; otherwise the next one is tried.
    auto tryFont = [&file](const std::string &path) {
        std::vector<uint8_t> bytes = hdFontReadFile(path);
        if (!hdFontUsable(bytes))
            return false;
        file.bytes = std::move(bytes);
        file.path = path;
        return true;
    };
    const char *forced = std::getenv("DQ8_HD_HUD_FONT_FILE");
    if (forced && *forced) {
        tryFont(forced);
        return file;
    }
    static constexpr const char *kCandidates[] = {"seguisb.ttf", "trebucbd.ttf",
                                                  "arialbd.ttf"};
    for (const char *name : kCandidates) {
        if (tryFont(fonts + name))
            break;
    }
    // Linux has no %SystemRoot%\Fonts: the bundled face stands in when no
    // candidate served.
    if (file.bytes.empty()) {
        const std::span<const uint8_t> builtin = hdFontBuiltinSansBold();
        if (!builtin.empty() && hdFontUsable(builtin)) {
            file.bytes.assign(builtin.begin(), builtin.end());
            file.path = "<built-in>";
        }
    }
    return file;
}

} // namespace dq8::gfx
