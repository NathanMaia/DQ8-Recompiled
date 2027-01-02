#version 450
#extension GL_GOOGLE_include_directive : require

// CRT Mattias: a GPU port of crt-mattias.slang, the "CRT Emulation" shader.
// Author: Mattias. Origin: https://www.shadertoy.com/view/lsB3DV, as
// crt/shaders/crt-mattias.slang in https://github.com/libretro/slang-shaders.
// License: the source file declares none. Shadertoy's default is CC BY-NC-SA 3.0
// (https://creativecommons.org/licenses/by-nc-sa/3.0/), assumed and not confirmed.
// This port is under that same assumed license (ShareAlike). This file is NOT under
// the project's GPL; see NOTICE.
// Changes from the original:
// - time is in seconds, not frames / 60; without animation it stays at 0;
// - the blur step and the scan lines follow the picture size (1080p reference);
// - scan lines: 8 taps over the pixel, depth 0.165 (0.15 sampled at a point, at
//   1080p with 258 lines), faded below 3 pixels per line;
// - the mask is 1 pixel wide up to 1440p and 2 pixels at 4K;
// - without animation the grain is at its mean (0.875); with it, per mask cell;
// - the picture is sampled with the linear filter (the preset uses nearest);
// - dropped: the unused x, and the row offset of the mask (under 0.01 px).
#include "crt_common.glsl"

layout(set = 2, binding = 0) uniform sampler2D picture;

const float kGhost = 0.05;

// The original's 5x5 blur weights, row by row from -2 to +2.
const float kBlurWeight[25] = float[25](
    0.00366, 0.01465, 0.02564, 0.01465, 0.00366,
    0.01465, 0.05861, 0.09524, 0.05861, 0.01465,
    0.02564, 0.09524, 0.15018, 0.09524, 0.02564,
    0.01465, 0.05861, 0.09524, 0.05861, 0.01465,
    0.00366, 0.01465, 0.02564, 0.01465, 0.00366);

// The original's rand(), with the mod() that keeps its sine argument small.
float rand(vec2 co) {
    return fract(sin(mod(dot(co, vec2(12.9898, 78.233)), 3.14)) * 43758.5453);
}

// The tube's barrel distortion, as the original's curve().
vec2 curve(vec2 uv) {
    uv = (uv - 0.5) * 2.2;
    uv.x *= 1.0 + pow(abs(uv.y) / 5.0, 2.0);
    uv.y *= 1.0 + pow(abs(uv.x) / 4.0, 2.0);
    return (uv / 2.0 + 0.5) * 0.92 + 0.04;
}

// One channel of the original's blur, in linear light. `chan` selects the
// channel; offs is in pixels of a 1080p picture.
float blur(vec2 tc, float offs, vec3 chan) {
    vec2 stride = offs * crt.tube.z * crt.size.zw;
    float sum = 0.0;
    for (int j = 0; j < 5; ++j) {
        for (int i = 0; i < 5; ++i) {
            vec2 at = tc + vec2(float(i - 2), float(j - 2)) * stride;
            sum += kBlurWeight[j * 5 + i] * pow(dot(texture(picture, at).rgb, chan), 2.2);
        }
    }
    return sum;
}

void main() {
    vec2 uv = gl_FragCoord.xy * crt.size.zw;
    uv = mix(uv, curve(uv), 0.5 * crt.look.z);

    // Derivatives are taken here, before any branch.
    float phase = uv.y * crt.tube.x;
    float w = linesPerPixel(phase);
    float g = contrast(w);
    float t = crt.look.w;

    // Each channel reads the picture at its own offset, with a wider blur and
    // a faint ghost. The original's +0.005 and -0.005 offsets cancel.
    const vec3 red = vec3(1.0, 0.0, 0.0);
    const vec3 green = vec3(0.0, 1.0, 0.0);
    const vec3 blue = vec3(0.0, 0.0, 1.0);
    vec3 col;
    col.r = blur(uv + vec2(0.0009), 1.2, red) + 0.2 * blur(uv + vec2(0.0009), 2.25, red) +
            kGhost * (1.0 - 0.299) * blur(uv + vec2(0.001) + 0.75 * vec2(0.01, -0.027), 7.0, red);
    col.g = blur(uv + vec2(0.0, -0.0015), 1.2, green) +
            0.2 * blur(uv + vec2(0.0, -0.0015), 1.75, green) +
            kGhost * (1.0 - 0.587) *
                blur(vec2(uv.x, uv.y - 0.002) + 0.75 * vec2(-0.022, -0.02), 5.0, green);
    col.b = blur(uv + vec2(-0.0015, 0.0), 1.2, blue) +
            0.2 * blur(uv + vec2(-0.0015, 0.0), 1.25, blue) +
            kGhost * (1.0 - 0.114) *
                blur(vec2(uv.x - 0.002, uv.y) + 0.75 * vec2(-0.02, 0.0), 3.0, blue);

    // Levels, vignette, tint and the gain of 3.8, as in the original.
    col = clamp(col * 0.4 + 0.6 * col * col, 0.0, 1.0);
    col *= pow(max(16.0 * uv.x * uv.y * (1.0 - uv.x) * (1.0 - uv.y), 0.0), 0.3);
    col *= vec3(0.95, 1.05, 0.95);
    col = mix(col, col * col, 0.3) * 3.8;

    // Per pixel: the mask on every other column, grain, flicker and brightness.
    // Without animation t is 0, so the flicker is 1.
    vec3 grain = vec3(0.875);
    if (crt.extra.x > 0.5) {
        vec2 cellUv = (floor(gl_FragCoord.xy / crt.tube.w) + 0.5) * crt.tube.w * crt.size.zw;
        vec2 seed = cellUv + 0.0001 * t;
        grain = vec3(1.0) - 0.25 * vec3(rand(seed), rand(seed + 0.3), rand(seed + 0.5));
    }
    float flicker = 1.0 + 0.0015 * sin(300.0 * t);
    vec3 post = col * (1.0 - 0.15 * cell(2.0)) * grain * flicker * crt.look.y;

    // Eight taps across the pixel. Each is capped at 1 in linear light, then
    // the average is encoded once.
    vec3 sum = vec3(0.0);
    for (int i = 0; i < kTaps; ++i) {
        float band = sin(kTau * (phase + tap(i) * w) + 3.5 * t);
        float s = pow(clamp(0.35 + 0.165 * g * band, 0.0, 1.0), 0.9);
        sum += min(post * s, 1.0);
    }
    outColor = vec4(pow(sum / float(kTaps), vec3(0.45)) * inside(uv, 0.0), 1.0);
}
