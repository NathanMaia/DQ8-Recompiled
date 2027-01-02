// CPU reference for the Mattias CRT: a port of the original crt-mattias.slang.
// crt_tests compares the GPU filter with it, and crt_preview draws it at 1080p.
//
// Original: "CRT Emulation" by Mattias, https://www.shadertoy.com/view/lsB3DV
// The file declares no license. Shadertoy's default is CC BY-NC-SA 3.0, assumed and
// not confirmed (https://creativecommons.org/licenses/by-nc-sa/3.0/). This port is
// under that same assumed license, not under the project's GPL; see NOTICE.
//
// Changes from the original, for a still comparison:
// - maskCell widens the mask's columns, which are 1 pixel in the original;
// - the time is an input (0 by default), so the flicker is 1;
// - rand() is fixed at its mean 0.5, so the grain is 0.875;
// - the scan phase is 2*pi*lines per picture height. At 258 lines on 1080 rows
//   this is the original's 1.5 rad per pixel.
// - blur steps are multiplied by blurScale (H/1080 in the GPU filter, 1 here).
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace dq8::gfx::crt_reference {

// An RGBA8 picture, top row first. Reads clamp to the edge, as the GPU does.
struct Picture {
    uint32_t width = 0;
    uint32_t height = 0;
    const uint8_t *rgba = nullptr;
};

struct MattiasOptions {
    double lines = 258.0;   // scan lines over the picture height
    double curvature = 0.5; // the original's CURVATURE preset
    double seconds = 0.0;   // animation time; 0 is a still picture
    double blurScale = 1.0; // blur step scale: H/1080 in the GPU filter
    uint32_t maskCell = 1;  // mask cell in pixels: H/1080 rounded, 2 at 4K
};

namespace detail {

constexpr double kTau = 6.28318530718;

// The original's 5x5 blur weights; row and column -2 to +2.
constexpr double kBlurWeights[5][5] = {
    {0.00366, 0.01465, 0.02564, 0.01465, 0.00366},
    {0.01465, 0.05861, 0.09524, 0.05861, 0.01465},
    {0.02564, 0.09524, 0.15018, 0.09524, 0.02564},
    {0.01465, 0.05861, 0.09524, 0.05861, 0.01465},
    {0.00366, 0.01465, 0.02564, 0.01465, 0.00366},
};

inline double texel(const Picture &pic, int x, int y, int channel) {
    const int cx = std::clamp(x, 0, static_cast<int>(pic.width) - 1);
    const int cy = std::clamp(y, 0, static_cast<int>(pic.height) - 1);
    return pic.rgba[(static_cast<size_t>(cy) * pic.width + cx) * 4u + channel] / 255.0;
}

// Bilinear sample of one encoded channel, as texture() does with a linear sampler.
inline double sampleEncoded(const Picture &pic, double u, double v, int channel) {
    const double fx = u * pic.width - 0.5;
    const double fy = v * pic.height - 0.5;
    const int x0 = static_cast<int>(std::floor(fx));
    const int y0 = static_cast<int>(std::floor(fy));
    const double tx = fx - x0;
    const double ty = fy - y0;
    const double top = texel(pic, x0, y0, channel) * (1.0 - tx) + texel(pic, x0 + 1, y0, channel) * tx;
    const double bottom =
        texel(pic, x0, y0 + 1, channel) * (1.0 - tx) + texel(pic, x0 + 1, y0 + 1, channel) * tx;
    return top * (1.0 - ty) + bottom * ty;
}

// The original's blur() for one channel: 25 taps, each linearised before the sum.
inline double blurChannel(const Picture &pic, double u, double v, double offs, double scale,
                          int channel) {
    const double dx = offs * scale / pic.width;
    const double dy = offs * scale / pic.height;
    double sum = 0.0;
    for (int j = -2; j <= 2; ++j)
        for (int i = -2; i <= 2; ++i)
            sum += kBlurWeights[j + 2][i + 2] *
                   std::pow(sampleEncoded(pic, u + i * dx, v + j * dy, channel), 2.2);
    return sum;
}

// The original's curve(): the tube's barrel distortion.
inline void curve(double &u, double &v) {
    double x = (u - 0.5) * 2.0 * 1.1;
    double y = (v - 0.5) * 2.0 * 1.1;
    x *= 1.0 + std::pow(std::fabs(y) / 5.0, 2.0);
    y *= 1.0 + std::pow(std::fabs(x) / 4.0, 2.0);
    u = (x / 2.0 + 0.5) * 0.92 + 0.04;
    v = (y / 2.0 + 0.5) * 0.92 + 0.04;
}

} // namespace detail

// Encoded RGB of pixel (x, y), each 0..1. Outside the curved tube it is black.
inline void mattiasPixel(const Picture &pic, uint32_t x, uint32_t y, const MattiasOptions &options,
                         double rgb[3]) {
    const double qx = (x + 0.5) / pic.width;
    const double qy = (y + 0.5) / pic.height;
    double cx = qx;
    double cy = qy;
    detail::curve(cx, cy);
    const double ux = qx + (cx - qx) * options.curvature; // mix(uv, curve(uv), CURVATURE)
    const double uy = qy + (cy - qy) * options.curvature;
    rgb[0] = rgb[1] = rgb[2] = 0.0;
    if (ux < 0.0 || ux > 1.0 || uy < 0.0 || uy > 1.0)
        return;

    using detail::blurChannel;
    const double s = options.blurScale;
    double col[3] = {
        blurChannel(pic, ux + 0.0009, uy + 0.0009, 1.2, s, 0) + 0.005,
        blurChannel(pic, ux, uy - 0.0015, 1.2, s, 1) + 0.005,
        blurChannel(pic, ux - 0.0015, uy, 1.2, s, 2) + 0.005,
    };
    col[0] += 0.2 * blurChannel(pic, ux + 0.0009, uy + 0.0009, 2.25, s, 0) - 0.005;
    col[1] += 0.2 * blurChannel(pic, ux, uy - 0.0015, 1.75, s, 1) - 0.005;
    col[2] += 0.2 * blurChannel(pic, ux - 0.0015, uy, 1.25, s, 2) - 0.005;
    constexpr double kGhost = 0.05;
    col[0] += kGhost * (1.0 - 0.299) *
              blurChannel(pic, 0.75 * 0.01 + ux + 0.001, 0.75 * -0.027 + uy + 0.001, 7.0, s, 0);
    col[1] += kGhost * (1.0 - 0.587) *
              blurChannel(pic, 0.75 * -0.022 + ux, 0.75 * -0.02 + uy - 0.002, 5.0, s, 1);
    col[2] += kGhost * (1.0 - 0.114) *
              blurChannel(pic, 0.75 * -0.02 + ux - 0.002, uy, 3.0, s, 2);

    const double vignette = std::pow(std::max(16.0 * ux * uy * (1.0 - ux) * (1.0 - uy), 0.0), 0.3);
    const double tint[3] = {0.95, 1.05, 0.95};
    const double scan = std::pow(
        std::clamp(0.35 + 0.15 * std::sin(detail::kTau * options.lines * uy + 3.5 * options.seconds),
                   0.0, 1.0),
        0.9);
    const double flicker = 1.0 + 0.0015 * std::sin(300.0 * options.seconds);
    const double grain = 1.0 - 0.25 * 0.5; // rand() at its mean
    // Every other mask cell is darker, as the original's mask (fragCoord.x + o).
    const double mask =
        1.0 - 0.15 * std::clamp((std::fmod(x / options.maskCell + 0.5, 2.0) - 1.0) * 2.0, 0.0, 1.0);
    for (int c = 0; c < 3; ++c) {
        double v = std::clamp(col[c] * 0.4 + 0.6 * col[c] * col[c], 0.0, 1.0);
        v *= vignette * tint[c];
        v = (v * 0.7 + v * v * 0.3) * 3.8; // mix(col, col * col, 0.3) * 3.8
        v *= scan * flicker * mask * grain;
        rgb[c] = std::clamp(std::pow(std::max(v, 0.0), 0.45), 0.0, 1.0);
    }
}

// The whole picture as RGBA8, alpha 255.
inline std::vector<uint8_t> mattiasFrame(const Picture &pic, const MattiasOptions &options) {
    std::vector<uint8_t> out(static_cast<size_t>(pic.width) * pic.height * 4u, 255u);
    for (uint32_t y = 0; y < pic.height; ++y)
        for (uint32_t x = 0; x < pic.width; ++x) {
            double rgb[3];
            mattiasPixel(pic, x, y, options, rgb);
            uint8_t *dst = out.data() + (static_cast<size_t>(y) * pic.width + x) * 4u;
            for (int c = 0; c < 3; ++c)
                dst[c] = static_cast<uint8_t>(std::lround(rgb[c] * 255.0));
        }
    return out;
}

} // namespace dq8::gfx::crt_reference
