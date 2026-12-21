#version 450
#extension GL_GOOGLE_include_directive : require

// Enhanced video, three passes over one shader; params.x picks the pass:
//   0  deblock: smooth-ramp 8x8 luma + gentle 16x16 chroma block edges;
//   1  FSR 1 EASU: the input frame at 2x;
//   2  FSR 1 RCAS (denoise): the scaled frame sharpened, written into the
//      scaled output texture, clamped to the frame bounds.
// SDL3 GPU: fragment textures are set 2, uniforms set 3.
#define A_GPU 1
#define A_GLSL 1
#define FSR_EASU_F 1
#define FSR_RCAS_F 1
#define FSR_RCAS_DENOISE 1
#include "../../../../../thirdparty/fsr1/ffx_a.h"
#include "../../../../../thirdparty/fsr1/ffx_fsr1.h"

layout(set = 2, binding = 0) uniform sampler2D sourceTexture;
layout(set = 3, binding = 0) uniform VideoParams {
    // x = pass, y = frame width, z = frame height (in source pixels),
    // w = outputScale (bits 0..7, default 2) | (sharpHundredths << 8, default 50 = 0.50 stops)
    uvec4 params;
} video;
layout(location = 0) out vec4 outColor;

const uint kPassDeblock = 0u;
const uint kPassEasu = 1u;

int outputScaleFactor() {
    uint s = video.params.w & 0xFFu;
    return int(s >= 2u ? s : 2u);
}

float rcasSharpnessStops() {
    uint hundredths = (video.params.w >> 8u) & 0xFFu;
    return hundredths == 0u ? 0.5 : float(hundredths) * 0.01;
}

// FSR reads its input through gathers of one colour channel.
AF4 FsrEasuRF(AF2 p) { return textureGather(sourceTexture, p, 0); }
AF4 FsrEasuGF(AF2 p) { return textureGather(sourceTexture, p, 1); }
AF4 FsrEasuBF(AF2 p) { return textureGather(sourceTexture, p, 2); }

AF4 FsrRcasLoadF(ASU2 p) {
    ivec2 last = ivec2(video.params.yz) * outputScaleFactor() - 1;
    return texelFetch(sourceTexture, clamp(p, ivec2(0), last), 0);
}
void FsrRcasInputF(inout AF1 r, inout AF1 g, inout AF1 b) {}

float maxChannel(vec3 v) { return max(max(v.r, v.g), v.b); }

// Position of the pixel at `k` along `axis`, keeping the other coordinate of pos.
ivec2 alongAxis(int axis, int k, ivec2 pos) {
    return axis == 0 ? ivec2(k, pos.y) : ivec2(pos.x, k);
}

// Correction that the block edge nearest to pos adds to pos, along one axis.
// 8x8 edges use a smooth-ramp strength cutoff (so moderately strong MPEG block
// steps are still softened without blurring true high-contrast edges).
// 16x16 edges additionally apply a gentle chroma-only correction for 4:2:0 blocks.
vec3 edgeCorrection(ivec2 pos, int axis) {
    int c = axis == 0 ? pos.x : pos.y;
    int frameSize = axis == 0 ? int(video.params.y) : int(video.params.z);
    int e = ((c + 2) / 8) * 8;
    if (e < c - 1 || e < 2 || e + 1 >= frameSize)
        return vec3(0.0);
    vec3 p1 = texelFetch(sourceTexture, alongAxis(axis, e - 2, pos), 0).rgb;
    vec3 p0 = texelFetch(sourceTexture, alongAxis(axis, e - 1, pos), 0).rgb;
    vec3 q0 = texelFetch(sourceTexture, alongAxis(axis, e, pos), 0).rgb;
    vec3 q1 = texelFetch(sourceTexture, alongAxis(axis, e + 1, pos), 0).rgb;
    vec3 d = q0 - p0;
    float wStep = 1.0 - smoothstep(14.0 / 255.0, 34.0 / 255.0, maxChannel(abs(d)));
    float wFlat = (1.0 - smoothstep(6.0 / 255.0, 16.0 / 255.0, maxChannel(abs(p1 - p0)))) *
                  (1.0 - smoothstep(6.0 / 255.0, 16.0 / 255.0, maxChannel(abs(q1 - q0))));
    float w = wStep * wFlat;

    float tapWeight = 0.0;
    if (c == e - 1) tapWeight = 3.0 / 8.0;
    else if (c == e) tapWeight = -3.0 / 8.0;
    else if (c == e - 2) tapWeight = 1.0 / 8.0;
    else tapWeight = -1.0 / 8.0; // c == e + 1

    vec3 corr = d * (tapWeight * w);

    // Gentle 16x16 chroma-only deblocking for 4:2:0 MPEG-2 macroblock seams.
    if ((e & 15) == 0) {
        const vec3 lumaW = vec3(0.299, 0.587, 0.114);
        vec3 dChroma = d - dot(d, lumaW);
        vec3 pChroma = (p1 - p0) - dot(p1 - p0, lumaW);
        vec3 qChroma = (q1 - q0) - dot(q1 - q0, lumaW);
        float cStep = 1.0 - smoothstep(18.0 / 255.0, 48.0 / 255.0, maxChannel(abs(dChroma)));
        float cFlat = (1.0 - smoothstep(8.0 / 255.0, 22.0 / 255.0, maxChannel(abs(pChroma)))) *
                      (1.0 - smoothstep(8.0 / 255.0, 22.0 / 255.0, maxChannel(abs(qChroma))));
        float cw = cStep * cFlat * (1.0 - w) * 0.5;
        corr += dChroma * (tapWeight * cw);
    }
    return corr;
}

void deblock() {
    ivec2 pos = ivec2(gl_FragCoord.xy);
    vec4 src = texelFetch(sourceTexture, pos, 0);
    vec3 rgb = src.rgb + edgeCorrection(pos, 0) + edgeCorrection(pos, 1);
    outColor = vec4(clamp(rgb, 0.0, 1.0), src.a);
}

void easu() {
    AU4 con0;
    AU4 con1;
    AU4 con2;
    AU4 con3;
    float fw = float(video.params.y);
    float fh = float(video.params.z);
    FsrEasuCon(con0, con1, con2, con3, fw, fh, fw, fh, 2.0 * fw, 2.0 * fh);
    AF3 pix;
    FsrEasuF(pix, AU2(gl_FragCoord.xy), con0, con1, con2, con3);
    // Alpha is carried through unchanged: the input texel nearest this pixel.
    outColor = vec4(pix, texelFetch(sourceTexture, ivec2(gl_FragCoord.xy) / 2, 0).a);
}

void rcas() {
    AU4 con;
    FsrRcasCon(con, rcasSharpnessStops());
    ivec2 last = ivec2(video.params.yz) * outputScaleFactor() - 1;
    ivec2 pos = clamp(ivec2(gl_FragCoord.xy), ivec2(0), last);
    AF1 r;
    AF1 g;
    AF1 b;
    FsrRcasF(r, g, b, AU2(pos), con);
    // Alpha is carried through unchanged from the texel at the clamped position.
    outColor = vec4(r, g, b, texelFetch(sourceTexture, pos, 0).a);
}

void main() {
    uint pass = video.params.x;
    if (pass == kPassDeblock)
        deblock();
    else if (pass == kPassEasu)
        easu();
    else
        rcas();
}
