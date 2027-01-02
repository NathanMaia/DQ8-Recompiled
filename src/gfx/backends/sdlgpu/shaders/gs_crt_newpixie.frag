#version 450
#extension GL_GOOGLE_include_directive : require

// NewPixie CRT: a port of the NewPixie preset of libretro/slang-shaders.
// Author: Mattias Gustavsson. Slang port: hunterk.
// Origin: https://github.com/libretro/slang-shaders, crt/shaders/newpixie/
// (newpixie-crt.slang, commit b928704). The blur is gs_crt_blur.frag.
// Licence: MIT or public domain, at your choice. Both texts follow, as the
// original has them.
//
// Changes from the original:
// - No temporal accumulation. The picture stands for the steady state of the
//   accumulate pass, 0.96 of the frame in encoded values. No frame image.
// - No wiggle, no 0.25 px line jitter, no flicker, no overscan and no global
//   offset. The curve keeps only its non-linear part, so zero is the identity.
// - Animation runs on seconds. The roll is 1631/96 rad/s, the apparent roll of
//   the original at 60 frames per second. Ghost rates are the original's times
//   60, each a whole number over 96, so the clock wrap does not show. Without
//   animation the roll and the ghosts stand at t = 0, and the grain is its mean.
// - Ghosts read the 9x9 blur of the tube-size copy, not the source frame.
// - Scanline depth 0.198 = 0.18 / 0.909, the pixel integral at 4.19 px per line.
//   Eight taps across the lines of each pixel, averaged in linear light.
// - Shadow mask in whole pixels (2 px at 4K). Points outside the curved screen
//   are black.
//
// The original works in y up, and so does this file. Texture rows are
// converted at each sample.
//
/*
------------------------------------------------------------------------------
This software is available under 2 licenses - you may choose the one you like.
------------------------------------------------------------------------------
ALTERNATIVE A - MIT License
Copyright (c) 2016 Mattias Gustavsson
Permission is hereby granted, free of charge, to any person obtaining a copy of
this software and associated documentation files (the "Software"), to deal in
the Software without restriction, including without limitation the rights to
use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies
of the Software, and to permit persons to whom the Software is furnished to do
so, subject to the following conditions:
The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.
THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
------------------------------------------------------------------------------
ALTERNATIVE B - Public Domain (www.unlicense.org)
This is free and unencumbered software released into the public domain.
Anyone is free to copy, modify, publish, use, compile, sell, or distribute this
software, either in source code form or as a compiled binary, for any purpose,
commercial or non-commercial, and by any means.
In jurisdictions that recognize copyright laws, the author or authors of this
software dedicate any and all copyright interest in the software to the public
domain. We make this dedication for the benefit of the public at large and to
the detriment of our heirs and successors. We intend this dedication to be an
overt act of relinquishment in perpetuity of all present and future rights to
this software under copyright law.
THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN
ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION
WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
------------------------------------------------------------------------------
*/

#include "crt_common.glsl"

layout(set = 2, binding = 0) uniform sampler2D picture;
layout(set = 2, binding = 1) uniform sampler2D blurred;

// 1.25 * 0.96^2.2: the original's sample gain, with its accumulate pass.
const float kGain = 1.14263;
// Animation rates in rad/s, each a whole number over 96 (see the header).
const float kRoll = 1631.0 / 96.0;
const float kRedX = 54.0;
const float kRedY = 7891.0 / 96.0;
const float kGreenX = 30.0;
const float kGreenY = 90.0;
const float kBlueX = 42.0;
const float kBlueY = 9389.0 / 96.0;
// Ghost offsets are scaled by the original's tsample factor.
const vec2 kGhostScale = vec2(1.025, 0.92);

// Linear light of encoded values, with the original's sample gain.
float toLinear(float encoded) { return pow(max(encoded, 0.0), 2.2) * kGain; }
vec3 toLinear(vec3 encoded) { return pow(max(encoded, vec3(0.0)), vec3(2.2)) * kGain; }

// Texture coordinates of a point given in y up.
vec2 textureAt(vec2 p) { return vec2(p.x, 1.0 - p.y); }

vec3 filmic(vec3 color) {
    vec3 x = max(vec3(0.0), color - 0.004);
    return (x * (6.2 * x + 0.5)) / (x * (6.2 * x + 1.7) + 0.06);
}

float rand(vec2 co) { return fract(sin(dot(co, vec2(12.9898, 78.233))) * 43758.5453); }

void main() {
    vec2 uv = gl_FragCoord.xy * crt.size.zw;
    vec2 p = vec2(uv.x, 1.0 - uv.y);
    float t = crt.extra.x * crt.look.w; // seconds; 0 without animation

    // Curve: only the non-linear part, with 60% of it as in the original.
    vec2 d = p - 0.5;
    vec2 q = d * 2.0 * crt.look.z * vec2(0.925, 1.095);
    float wx = 1.0 + (q.y / 4.0) * (q.y / 4.0);
    float wy = 1.0 + (q.x * wx / 3.0) * (q.x * wx / 3.0);
    vec2 c = 0.5 + d * mix(vec2(1.0), vec2(wx, wy), 0.6);
    // The original's curved coordinate (its curve(), overscan included, mixed 40%
    // with the screen coordinate). Only the vignette and the ghost wobble use it.
    vec2 cv = mix(0.5 + 0.92 * d * vec2(0.925, 1.095) * vec2(wx, wy), p, 0.4);

    float phase = c.y * crt.tube.x;
    float w = linesPerPixel(phase);
    float g = contrast(w);

    // The picture with the original's colour offsets, and its black lift.
    vec3 col = vec3(
        toLinear(texture(picture, textureAt(c + vec2(0.0009, 0.0009))).r),
        toLinear(texture(picture, textureAt(c + vec2(0.0, -0.0011))).g),
        toLinear(texture(picture, textureAt(c + vec2(-0.0015, 0.0))).b)) + 0.02;

    // Ghosts: the blur, offset up and to the right, each colour with its own
    // wobble, as in the original.
    vec2 wobbleR = 0.00245 * vec2(sin(1.0 / 7.0 + 15.0 * cv.y + kRedX * t),
                                  sin(2.0 / 7.0 + 10.0 * cv.y + kRedY * t));
    vec2 wobbleG = 0.00245 * vec2(cos(1.0 / 9.0 + 15.0 * cv.y + kGreenX * t),
                                  sin(2.0 / 9.0 + 10.0 * cv.y + kGreenY * t));
    vec2 wobbleB = 0.00245 * vec2(sin(2.0 / 3.0 + 15.0 * cv.y + kBlueX * t),
                                  cos(2.0 / 3.0 + 10.0 * cv.y + kBlueY * t));
    vec3 ghostR = toLinear(texture(blurred, textureAt(c + kGhostScale * (vec2(-0.0109, -0.02195) + wobbleR))).rgb)
                  * vec3(0.5, 0.25, 0.25);
    vec3 ghostG = toLinear(texture(blurred, textureAt(c + kGhostScale * (vec2(-0.01615, -0.019) + wobbleG))).rgb)
                  * vec3(0.25, 0.5, 0.25);
    vec3 ghostB = toLinear(texture(blurred, textureAt(c + kGhostScale * (vec2(-0.01645, -0.00255) + wobbleB))).rgb)
                  * vec3(0.25, 0.25, 0.5);

    // Ghosts show more on bright areas.
    float lum = clamp(dot(col, vec3(0.299, 0.587, 0.114)), 0.0, 1.0);
    float bright = 0.85 * lum * lum + 0.15;
    vec3 fr = clamp(3.0 * ghostR, 0.0, 1.0);
    vec3 fg = clamp(3.0 * ghostG, 0.0, 1.0);
    vec3 fb = clamp(3.0 * ghostB, 0.0, 1.0);
    col += 0.15 * bright * (0.701 * fr * fr + 0.413 * fg * fg + 0.886 * fb * fb);

    // Levels and vignette, as in the original.
    col *= vec3(0.95, 1.05, 0.95);
    col = clamp(col * 1.3 + 0.75 * col * col + 1.25 * col * col * col * col * col, 0.0, 10.0);
    float vig = 0.01 + 16.0 * cv.x * cv.y * (1.0 - cv.x) * (1.0 - cv.y);
    col *= 1.3 * sqrt(max(vig, 0.0));

    // Shadow mask in whole pixels, brightness, and the noise. Without animation
    // the noise is its mean, 0.015 * 0.4.
    float mask = 1.0 - 0.23 * min((cell(3.0) + 0.5) / 2.0, 1.0);
    vec3 lit = col * mask * crt.look.y;
    vec3 grain = vec3(0.006);
    if (crt.extra.x > 0.5) {
        float frames = mod(60.0 * t, 640.0);
        vec2 seed = gl_FragCoord.xy;
        grain = 0.015 * pow(vec3(rand(seed + frames), rand(seed + 2.0 * frames),
                                  rand(seed + 3.0 * frames)), vec3(1.5));
    }

    // Eight taps across the lines of the pixel, averaged in linear light.
    vec3 sum = vec3(0.0);
    for (int k = 0; k < kTaps; ++k) {
        float band = clamp(0.35 - 0.198 * g * sin(kTau * (phase + tap(k) * w) + kRoll * t), 0.0, 1.0);
        vec3 shown = max(filmic(lit * pow(band, 0.9)) - grain, 0.0);
        sum += pow(shown, vec3(2.2));
    }
    outColor = vec4(encode(sum / float(kTaps)) * inside(c, 0.0), 1.0);
}
