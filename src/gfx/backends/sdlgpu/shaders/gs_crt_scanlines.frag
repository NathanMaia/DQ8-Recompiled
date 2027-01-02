#version 450
#extension GL_GOOGLE_include_directive : require

// Scanlines: this project's own design, with no third-party code. Each output
// line is a cosine band over the source lines. The band depth follows the line
// density, so the bands fade out rather than alias below 3 pixels per line.
#include "crt_common.glsl"

layout(set = 2, binding = 0) uniform sampler2D picture;

void main() {
    vec2 uv = gl_FragCoord.xy * crt.size.zw;
    vec2 d = uv - 0.5;
    uv += d * d.yx * d.yx * vec2(0.12, 0.16) * crt.look.z;

    float phase = uv.y * crt.tube.x;
    float w = linesPerPixel(phase);
    float g = contrast(w);
    vec3 c = pow(texture(picture, uv).rgb, vec3(2.2));
    // Bright areas show the lines less.
    float lum = dot(c, vec3(0.2126, 0.7152, 0.0722));
    float depth = min(0.7 * g, 1.0) * mix(1.0, 0.55, sqrt(lum));

    // The gain that makes up for the bands goes with them: none with scanlines at 0.
    float gain = 1.0 + 0.2 * min(g, 1.0);

    // Average the taps in linear light, and encode once after the average.
    vec3 sum = vec3(0.0);
    for (int i = 0; i < kTaps; ++i) {
        float band = 0.5 + 0.5 * cos(kTau * (phase + tap(i) * w) + 3.5 * crt.look.w);
        sum += min(c * (1.0 - depth * band) * gain * crt.look.y, 1.0);
    }
    outColor = vec4(encode(sum / float(kTaps)) * inside(uv, 0.0), 1.0);
}
