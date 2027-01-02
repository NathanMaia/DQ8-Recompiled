#version 450
#extension GL_GOOGLE_include_directive : require

/*
 * CRT-Consumer
 *
 * Based on crt-consumer.slang from libretro/slang-shaders, the file
 * crt/shaders/crt-consumer.slang (https://github.com/libretro/slang-shaders), at the
 * values of crt/crt-consumer.slangp, which has no overrides. The original's colour
 * temperature comment credits GUEST.R-DR.VENOM; the file has no copyright line.
 * Licence: GNU General Public License, version 2 or (at your option) any later version.
 * The licence notice of the original, kept as it is:

   This program is free software; you can redistribute it and/or
   modify it under the terms of the GNU General Public License
   as published by the Free Software Foundation; either version 2
   of the License, or (at your option) any later version.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA  02111-1307, USA.

 * Changes from the original:
 * - Lines are drawn at the chosen line count, not at the source height. The
 *   original skips them above 400 lines, so they also show above that here.
 * - Pre-scale and interlacing are left out: the picture is already at output size.
 *   The original's field dimming only applies above 400 lines.
 * - Glow reads the tube-size copy (slot 1) with the original's 7x7 taps, through
 *   the linear filter.
 * - The mask uses whole pixels (cell(2)), not fract(x * 0.4999), which drifts.
 * - Scanlines at 0 leave the lines out without darkening the picture. The mask,
 *   boost and glow stay on, as in the original.
 * - Taps are averaged in linear light, then encoded. Brightness multiplies that
 *   linear light and clips at 1.
 * - Corners: the preset's 0.03 of the width, with a one-pixel edge (the original's
 *   smoothness is 400).
 */

#include "crt_common.glsl"

layout(set = 2, binding = 0) uniform sampler2D picture;
layout(set = 2, binding = 1) uniform sampler2D soft;

// Values of crt-consumer.slangp.
const float kBeamStart = 6.0;  // beam across the line: mix(6, 8, t)
const float kBeamEnd = 8.0;
const float kWidthDark = 1.45; // line width: mix(1.45, 1.05, luma)
const float kWidthBright = 1.05;
const float kPreserve = 0.98;  // white keeps its colour under the mask
const float kBoostDark = 1.25; // bright boost: mix(1.25, 1.0, brightest channel)
const float kBoostBright = 1.0;
const float kGlowStrength = 0.3;
const float kGamma = 2.25;     // the original's output gamma
const float kMaskDark = 0.2;
const float kWarpX = 0.03;     // curvature, at curvature 50%
const float kWarpY = 0.04;
const vec2 kConvergence = vec2(0.25, 0.1); // in tube texels: blurx, blury
const float kCorner = 0.03;    // corner size, as a fraction of the width
const vec3 kLuma = vec3(0.3, 0.6, 0.1);

// Light of one beam half at t across the line (0..1), for a line of luma l.
float beam(float t, float l) {
    float x = t * mix(kWidthDark, kWidthBright, l);
    return exp2(-mix(kBeamStart, kBeamEnd, t) * x * x);
}

// Light across one line at phase p: the two halves meet at the line edge.
float lineLight(float p, float l) {
    float t = fract(p - 0.5);
    return beam(t, l) + beam(1.0 - t, l);
}

void main() {
    // Curvature, as the original's Warp: this pixel's sample position.
    float z = crt.look.z;
    vec2 uv = gl_FragCoord.xy * crt.size.zw;
    vec2 d = uv * 2.0 - 1.0;
    d *= vec2(1.0 + d.y * d.y * kWarpX * z, 1.0 + d.x * d.x * kWarpY * z);
    uv = d * 0.5 + 0.5;

    float phase = uv.y * crt.tube.x;
    float w = linesPerPixel(phase);
    // Line density: 1 from 3 pixels per line, 0 at 2. contrast() also takes the
    // scanline setting, so it is not used here.
    float density = clamp(1.0 / w - 2.0, 0.0, 1.0);

    // Convergence: the original's weights over three taps, in tube texels.
    vec2 shift = kConvergence / vec2(crt.tube.y, crt.tube.x);
    vec3 plus = texture(picture, uv + shift).rgb;
    vec3 mid = texture(picture, uv).rgb;
    vec3 minus = texture(picture, uv - shift).rgb;
    vec3 raw = vec3(plus.r * 0.5 + mid.r * 0.5,
                    plus.g * 0.25 + mid.g * 0.5 + minus.g * 0.25,
                    mid.b * 0.5 + minus.b * 0.5);
    vec3 c = 2.0 * pow(raw, vec3(2.8)) - pow(raw, vec3(3.6));
    float l = dot(c, kLuma);

    // Mean light over a whole line: what a pixel that covers a full line sees.
    float lineMean = 0.0;
    for (int i = 0; i < kTaps; ++i)
        lineMean += lineLight((float(i) + 0.5) / float(kTaps), l);
    lineMean /= float(kTaps);

    // Magenta and green columns, one mask cell each (1 pixel, 2 at 4K). Both have
    // the same mean, so a grey stays grey.
    vec3 mask = cell(2.0) < 0.5 ? vec3(1.0, kMaskDark, 1.0) : vec3(kMaskDark, 1.0, kMaskDark);

    // Glow: 7x7 taps one tube texel apart around the sample position, read with
    // the linear filter as the original's glow0 (glow = 3).
    vec2 texelSize = 1.0 / vec2(textureSize(soft, 0));
    vec3 glow = vec3(0.0);
    for (int y = -3; y <= 3; ++y) {
        for (int x = -3; x <= 3; ++x) {
            vec3 v = texture(soft, uv + vec2(x, y) * texelSize).rgb;
            glow += v * v;
        }
    }
    glow *= kGlowStrength / 81.0;

    // Scanlines at 0 leave the light at 1. Below 3 pixels per line the beam
    // fades to the mean.
    vec3 sum = vec3(0.0);
    for (int i = 0; i < kTaps; ++i) {
        float beamLight = mix(lineMean, lineLight(phase + tap(i) * w, l), density);
        float scan = max(mix(1.0, beamLight, crt.look.x), 0.0);
        vec3 col = c * scan;
        col *= mix(mask, vec3(1.0), dot(col, kLuma) * kPreserve);
        col *= mix(kBoostDark, kBoostBright, max(max(col.r, col.g), col.b));
        col = pow(col, vec3(1.0 / kGamma)) + glow;
        // Clip as the output does, then go to linear light for the average.
        col = pow(clamp(col, 0.0, 1.0), vec3(2.2));
        sum += min(col * crt.look.y, 1.0);
    }

    // Corners: the preset's width fraction, converted to heights for inside().
    float corner = kCorner * crt.size.x * crt.size.w * min(z, 1.0);
    outColor = vec4(encode(sum / float(kTaps)) * inside(uv, corner), 1.0);
}
