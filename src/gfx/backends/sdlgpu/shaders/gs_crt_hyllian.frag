#version 450
#extension GL_GOOGLE_include_directive : require

/*
    Hyllian's CRT Shader, ported to DQ8 as one pass: the core of crt-hyllian.

    Copyright (C) 2011-2024 Hyllian

    Permission is hereby granted, free of charge, to any person obtaining a copy
    of this software and associated documentation files (the "Software"), to deal
    in the Software without restriction, including without limitation the rights
    to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
    copies of the Software, and to permit persons to whom the Software is
    furnished to do so, subject to the following conditions:

    The above copyright notice and this permission notice shall be included in
    all copies or substantial portions of the Software.

    THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
    IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
    FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
    AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
    LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
    OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
    THE SOFTWARE.

    Author: Hyllian.
    Origin: https://github.com/libretro/slang-shaders/tree/master/crt
            crt-hyllian.slangp, shaders/hyllian/crt-hyllian-base.slang (scanlines),
            shaders/hyllian/support/glow/blur-glow-mask-geom.slang (curvature, mask).
    License: MIT, as stated above. The curvature and mask code comes from
            blur-glow-mask-geom.slang, which has no license header of its own.
            Its mask code is pasted from include/subpixel_masks.h (hunterk, public domain).

    Changes from the original:
    - Kept: scanline profile (strength 0.56, soft beam), sphere curvature (radius 5
      at curvature 50), aperture-grille mask (magenta and green, mask gamma 2.4),
      input gamma 2.4 and output gamma 2.2.
    - Dropped: the LUT, glow, the horizontal cubic filter and anti-ringing (both
      are the identity at output size), the 400-line cutoff, the other masks and
      the other modes.
    - The line count is the setting `lines`, not the height of the source. Lines
      fade by density instead of by the cutoff, so they stay on above 400 lines.
    - Eight taps averaged in linear light. The mask uses whole pixels (2 at 4K).
    - Corners cut with a one-pixel edge. No time dependence.
*/

#include "crt_common.glsl"

layout(set = 2, binding = 0) uniform sampler2D picture;

const float kPi = 3.14159265;
const vec3 kMagenta = vec3(1.0, 0.0, 1.0);
const vec3 kGreen = vec3(0.0, 1.0, 0.0);

// Sphere curvature of the preset, with k = 1 / radius. Curvature 50 is radius 5.
// k = 0 is flat.
vec2 warp(vec2 uv, float z) {
    float k = 0.2 * z;
    vec2 u = 2.0 * uv - 1.0;
    u *= sqrt((1.0 - k * k) / (1.0 - k * k * dot(u, u)));
    return u * 0.5 + 0.5;
}

void main() {
    vec2 uv = warp(gl_FragCoord.xy * crt.size.zw, crt.look.z);

    float phase = uv.y * crt.tube.x;
    float w = linesPerPixel(phase);
    float g = contrast(w);

    // Linear light, with the preset's input gamma of 2.4.
    vec3 c = pow(texture(picture, uv).rgb, vec3(2.4));
    // Beam width per channel. The profile is two gaussians, one per line.
    vec3 l = mix(vec3(0.72), vec3(1.0), c);
    vec3 a = 16.0 * pow(vec3(0.56) / (l * l), vec3(2.0));
    // Mean of the profile over one line.
    vec3 lineMean = sqrt(kPi / a);

    // Aperture grille: magenta and green, in whole pixels.
    vec3 mask = cell(2.0) < 0.5 ? kMagenta : kGreen;
    vec3 maskGamma = 1.4 * mask + 1.0;

    // Average the taps in linear light, and encode once after the average.
    vec3 sum = vec3(0.0);
    for (int i = 0; i < kTaps; ++i) {
        float t = fract(phase + tap(i) * w - 0.5);
        vec3 profile = exp(-a * t * t) + exp(-a * (1.0 - t) * (1.0 - t));
        vec3 lin = c * max(mix(lineMean, profile, g), 0.0) * crt.look.y;
        vec3 e = encode(lin);
        e = mask + (1.0 - 2.0 * mask) * pow(abs(mask - e), maskGamma);
        sum += pow(e, vec3(2.2));
    }
    outColor = vec4(encode(sum / float(kTaps)) * inside(uv, 0.02 * min(crt.look.z, 1.0)), 1.0);
}
