#include "gfx/gs/gs_button_icons.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <initializer_list>

namespace dq8::gfx {

namespace {

struct Rgb {
    uint8_t r;
    uint8_t g;
    uint8_t b;
};

// The dark outline is also the colour of every transparent texel. A filtered
// edge then fades towards the outline, not towards whatever the PS2 art left
// in the cell, so no halo shows.
constexpr Rgb kOutline{10u, 10u, 12u};
constexpr Rgb kFill{46u, 46u, 52u};
constexpr Rgb kLightText{200u, 202u, 206u};
constexpr Rgb kXboxShoulderText{246u, 247u, 255u};
// The face colours of letterColor in src/ui/ui_glyphs.cpp.
constexpr Rgb kXboxA{110u, 204u, 104u};
constexpr Rgb kXboxB{232u, 92u, 80u};
constexpr Rgb kXboxX{84u, 148u, 244u};
constexpr Rgb kXboxY{244u, 204u, 76u};

// Coverage is sampled on a kSamples x kSamples grid inside each texel.
constexpr int kSamples = 4;
constexpr double kSampleCount = kSamples * kSamples;
constexpr double kPi = 3.14159265358979323846;
constexpr double kHalfPi = kPi / 2.0;
// Thickness of the dark rim, in texels.
constexpr double kRingWidth = 1.3;

struct Point {
    double x;
    double y;
};

double distance(Point a, Point b) {
    return std::hypot(a.x - b.x, a.y - b.y);
}

// One button: where it sits in the atlas, its shape and the letters on it.
struct Button {
    uint32_t x;
    uint32_t y;
    uint32_t width;
    uint32_t height;
    // A disc for the face buttons, a rounded bar for the shoulders.
    bool round;
    const char *label;
    Rgb text;
};

// Cell order matches gsButtonIcons. The positions are the atlas cells the PS2
// art occupies; see the bounding boxes measured on the 256x256 dump.
constexpr Button kXboxButtons[8] = {
    {0u, 20u, 22u, 22u, true, "B", kXboxB},
    {22u, 20u, 22u, 22u, true, "Y", kXboxY},
    {44u, 20u, 22u, 22u, true, "X", kXboxX},
    {66u, 20u, 22u, 22u, true, "A", kXboxA},
    {5u, 0u, 22u, 20u, false, "LT", kXboxShoulderText},
    {37u, 0u, 22u, 20u, false, "LB", kXboxShoulderText},
    {69u, 0u, 22u, 20u, false, "RB", kXboxShoulderText},
    {101u, 0u, 22u, 20u, false, "RT", kXboxShoulderText},
};

constexpr Button kNintendoButtons[8] = {
    {0u, 20u, 22u, 22u, true, "A", kLightText},
    {22u, 20u, 22u, 22u, true, "X", kLightText},
    {44u, 20u, 22u, 22u, true, "Y", kLightText},
    {66u, 20u, 22u, 22u, true, "B", kLightText},
    {5u, 0u, 22u, 20u, false, "ZL", kLightText},
    {37u, 0u, 22u, 20u, false, "L", kLightText},
    {69u, 0u, 22u, 20u, false, "R", kLightText},
    {101u, 0u, 22u, 20u, false, "ZR", kLightText},
};

// An elliptical arc centred on `centre`, swept from a0 to a1 radians. Angles
// are measured as atan2 of (y, x), so -pi/2 is the top and +pi/2 the bottom.
struct Arc {
    Point centre;
    double rx;
    double ry;
    double a0;
    double a1;
};

double segmentDistance(Point p, Point a, Point b) {
    const double dx = b.x - a.x;
    const double dy = b.y - a.y;
    const double len2 = dx * dx + dy * dy;
    double t = len2 > 0.0 ? ((p.x - a.x) * dx + (p.y - a.y) * dy) / len2 : 0.0;
    t = std::clamp(t, 0.0, 1.0);
    return distance(p, Point{a.x + t * dx, a.y + t * dy});
}

// Exact for circles; for ellipses the radial error is scaled by the smaller
// radius, which is close enough for strokes a texel or two thick.
double arcDistance(Point p, const Arc &arc) {
    const double qx = (p.x - arc.centre.x) / arc.rx;
    const double qy = (p.y - arc.centre.y) / arc.ry;
    double rel = std::atan2(qy, qx) - arc.a0;
    while (rel < 0.0)
        rel += 2.0 * kPi;
    while (rel >= 2.0 * kPi)
        rel -= 2.0 * kPi;
    if (rel <= arc.a1 - arc.a0)
        return std::fabs(std::sqrt(qx * qx + qy * qy) - 1.0) * std::min(arc.rx, arc.ry);
    const Point e0{arc.centre.x + arc.rx * std::cos(arc.a0), arc.centre.y + arc.ry * std::sin(arc.a0)};
    const Point e1{arc.centre.x + arc.rx * std::cos(arc.a1), arc.centre.y + arc.ry * std::sin(arc.a1)};
    return std::min(distance(p, e0), distance(p, e1));
}

// Distance from p to the strokes of one letter drawn in the box (x, y, w, h).
// Strokes are given in box units, 0 to 1 on each axis.
double letterDistance(char letter, Point p, double x, double y, double w, double h) {
    auto at = [&](double u, double v) { return Point{x + u * w, y + v * h}; };
    auto seg = [&](double u0, double v0, double u1, double v1) {
        return segmentDistance(p, at(u0, v0), at(u1, v1));
    };
    // A right half-ellipse with its centre at (u, v), radii (ur, vr) in box units.
    auto bowl = [&](double u, double v, double ur, double vr) {
        const Point c = at(u, v);
        return arcDistance(p, Arc{c, ur * w, vr * h, -kHalfPi, kHalfPi});
    };
    switch (letter) {
    case 'A':
        return std::min({seg(0.0, 1.0, 0.5, 0.0), seg(0.5, 0.0, 1.0, 1.0), seg(0.22, 0.62, 0.78, 0.62)});
    case 'B':
        return std::min({seg(0.0, 0.0, 0.0, 1.0), seg(0.0, 0.0, 0.5, 0.0), seg(0.0, 0.5, 0.5, 0.5),
                         seg(0.0, 1.0, 0.5, 1.0), bowl(0.5, 0.25, 0.5, 0.25), bowl(0.5, 0.75, 0.5, 0.25)});
    case 'L':
        return std::min(seg(0.0, 0.0, 0.0, 1.0), seg(0.0, 1.0, 0.8, 1.0));
    case 'R':
        return std::min({seg(0.0, 0.0, 0.0, 1.0), seg(0.0, 0.0, 0.5, 0.0), bowl(0.5, 0.25, 0.5, 0.25),
                         seg(0.0, 0.5, 0.5, 0.5), seg(0.5, 0.5, 1.0, 1.0)});
    case 'T':
        return std::min(seg(0.0, 0.0, 1.0, 0.0), seg(0.5, 0.0, 0.5, 1.0));
    case 'X':
        return std::min(seg(0.0, 0.0, 1.0, 1.0), seg(1.0, 0.0, 0.0, 1.0));
    case 'Y':
        return std::min({seg(0.0, 0.0, 0.5, 0.5), seg(1.0, 0.0, 0.5, 0.5), seg(0.5, 0.5, 0.5, 1.0)});
    case 'Z':
        return std::min({seg(0.0, 0.0, 1.0, 0.0), seg(1.0, 0.0, 0.0, 1.0), seg(0.0, 1.0, 1.0, 1.0)});
    default:
        return 1e9;
    }
}

// Distance from p to a word set in letter boxes of w x h, `gap` apart and
// centred on (cx, cy).
double labelDistance(const char *label, Point p, double cx, double cy, double w, double h,
                     double gap) {
    const size_t count = std::strlen(label);
    const double total = static_cast<double>(count) * w + static_cast<double>(count - 1u) * gap;
    double best = 1e9;
    for (size_t i = 0u; i < count; ++i) {
        const double left = cx - total / 2.0 + static_cast<double>(i) * (w + gap);
        best = std::min(best, letterDistance(label[i], p, left, cy - h / 2.0, w, h));
    }
    return best;
}

// Signed distance to the outer edge of the button, negative inside. The disc
// is centred in its 22x22 cell; the bar is 21 wide and 17 tall, centred at
// (11, 9.5) in its 22x20 cell, with a corner radius of 4.
double shapeDistance(const Button &button, Point p) {
    if (!button.round) {
        const double hx = 10.5 - 4.0;
        const double hy = 8.5 - 4.0;
        const double qx = std::fabs(p.x - 11.0) - hx;
        const double qy = std::fabs(p.y - 9.5) - hy;
        const double ox = std::max(qx, 0.0);
        const double oy = std::max(qy, 0.0);
        return std::sqrt(ox * ox + oy * oy) + std::min(std::max(qx, qy), 0.0) - 4.0;
    }
    return std::hypot(p.x - 11.0, p.y - 11.0) - 10.0;
}

GsButtonIcon renderButton(const Button &button) {
    GsButtonIcon icon;
    icon.x = button.x;
    icon.y = button.y;
    icon.width = button.width;
    icon.height = button.height;
    icon.rgba.assign(static_cast<size_t>(button.width) * button.height * 4u, 0u);

    // Face letters are 8x10 with a 2-texel stroke; shoulder letters 7x9 with a
    // 1.6-texel stroke, two of them side by side.
    const double letterW = button.round ? 8.0 : 7.0;
    const double letterH = button.round ? 10.0 : 9.0;
    const double letterGap = button.round ? 0.0 : 2.0;
    const double letterCy = button.round ? 11.0 : 9.5;
    const double strokeHalf = button.round ? 1.0 : 0.8;

    for (uint32_t py = 0u; py < button.height; ++py) {
        for (uint32_t px = 0u; px < button.width; ++px) {
            uint32_t covered = 0u;
            uint32_t sumR = 0u;
            uint32_t sumG = 0u;
            uint32_t sumB = 0u;
            for (int sy = 0; sy < kSamples; ++sy) {
                for (int sx = 0; sx < kSamples; ++sx) {
                    const Point p{static_cast<double>(px) + (sx + 0.5) / kSamples,
                                  static_cast<double>(py) + (sy + 0.5) / kSamples};
                    const double d = shapeDistance(button, p);
                    if (d > 0.0)
                        continue;
                    Rgb colour = d > -kRingWidth ? kOutline : kFill;
                    if (labelDistance(button.label, p, 11.0, letterCy, letterW, letterH, letterGap) <
                        strokeHalf)
                        colour = button.text;
                    ++covered;
                    sumR += colour.r;
                    sumG += colour.g;
                    sumB += colour.b;
                }
            }
            uint8_t *dst = &icon.rgba[(static_cast<size_t>(py) * button.width + px) * 4u];
            if (covered == 0u) {
                dst[0] = kOutline.r;
                dst[1] = kOutline.g;
                dst[2] = kOutline.b;
                dst[3] = 0u;
                continue;
            }
            const uint32_t n = covered;
            dst[0] = static_cast<uint8_t>((sumR + n / 2u) / n);
            dst[1] = static_cast<uint8_t>((sumG + n / 2u) / n);
            dst[2] = static_cast<uint8_t>((sumB + n / 2u) / n);
            // Full coverage is 0x80, the GS's opaque alpha.
            dst[3] = static_cast<uint8_t>((n * 0x80u + kSamples * kSamples / 2u) /
                                          static_cast<uint32_t>(kSampleCount));
        }
    }
    return icon;
}

} // namespace

std::vector<GsButtonIcon> gsButtonIcons(GsButtonIcons style) {
    std::vector<GsButtonIcon> icons;
    const Button *buttons = nullptr;
    switch (style) {
    case GsButtonIcons::Xbox:
        buttons = kXboxButtons;
        break;
    case GsButtonIcons::Nintendo:
        buttons = kNintendoButtons;
        break;
    case GsButtonIcons::Original:
        return icons;
    }
    if (!buttons)
        return icons;
    icons.reserve(8u);
    for (size_t i = 0u; i < 8u; ++i)
        icons.push_back(renderButton(buttons[i]));
    return icons;
}

const char *gsButtonIconsName(GsButtonIcons style) {
    switch (style) {
    case GsButtonIcons::Xbox:
        return "xbox";
    case GsButtonIcons::Nintendo:
        return "nintendo";
    case GsButtonIcons::Original:
        break;
    }
    return "original";
}

} // namespace dq8::gfx
