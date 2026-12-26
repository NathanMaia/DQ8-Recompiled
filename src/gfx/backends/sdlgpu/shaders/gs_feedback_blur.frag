#version 450

// Multi-stage recursive additive self-feedback blur for GS CT32 targets.
// Combines 1 or 2 sequential fullscreen additive passes (TFX_MODULATE, CLAMP,
// linear, no depth/alpha test) per ping-pong render pass with hardware bilinear
// fetches and zero intermediate copies. The device never gives one dispatch more
// than two passes (runFeedbackBlurChain), so the second pass is the deepest.
//
// Every texel of the surface is covered by a pass when its own sample point
// (texel / scale, the one the rasteriser uses for it) lies in the pass rect. A
// read of an earlier pass's output is filtered from the texels around the sample,
// each decided that way, so a rect edge between a texel centre and its sample
// point (a pass ending at 31.5 covers row 31) matches the unfused path.

layout(set = 2, binding = 0) uniform sampler2D srcTex;

layout(set = 3, binding = 0) uniform BlurParams {
    // xy: target size in GS pixels, z: scale, w: 0.5 / scale
    vec4 targetInfo;
    // x: passCount (1..2), y: tcc (0 or 1), z: fst (0 or 1), w: unused
    uvec4 flags;
    // Per-pass affine UV transform: uv = p * affine[i].xy + affine[i].zw (GS texels)
    vec4 affine[4];
    // Per-pass coverage rect in GS pixels: (x0, y0, x1, y1)
    vec4 rect[4];
    // Per-pass RGB * TFX_SCALE in xyz; A * TFX_SCALE (if tcc) or constant A in w
    vec4 weight[4];
} params;

layout(location = 0) out vec4 outColor;

bool inRect(int i, vec2 p) {
    vec4 r = params.rect[i];
    return p.x >= r.x && p.x < r.z && p.y >= r.y && p.y < r.w;
}

vec2 mapPass(int i, vec2 p) {
    vec4 a = params.affine[i];
    return p * a.xy + a.zw;
}

// The GS texel coordinate a fetch reads: FST sampling at 1x snaps to 1/16 pixel.
vec2 readCoord(vec2 uvGs) {
    if (params.flags.z != 0u && params.targetInfo.z <= 1.0)
        return floor((uvGs - 0.5) * 16.0 + 0.002) / 16.0 + 0.5;
    return uvGs;
}

vec4 sampleSrc(vec2 uvGs) {
    return texture(srcTex, readCoord(uvGs) / params.targetInfo.xy);
}

vec4 combinePass(int i, vec4 dst, vec4 src) {
    vec4 w = params.weight[i];
    vec4 modColor;
    modColor.rgb = clamp(src.rgb * w.rgb, 0.0, 1.0);
    modColor.a = (params.flags.y != 0u) ? clamp(src.a * w.a, 0.0, 1.0) : w.a;
    // GS fixed-function blend with blendEnabled: adds RGB (Cs*1 + Cd*1) and
    // stores source alpha directly (As*1 + Ad*0).
    return vec4(clamp(dst.rgb + modColor.rgb, 0.0, 1.0), modColor.a);
}

// Pass 0 at one texel of the surface, as the unfused path writes it: the texel's own
// sample point decides coverage, and the texel is read at that point.
vec4 pass0Texel(ivec2 texel) {
    vec2 gs = vec2(texel) / params.targetInfo.z;
    vec4 d = texelFetch(srcTex, texel, 0);
    if (!inRect(0, gs))
        return d;
    // The unfused path stores this pass in an RGBA8 target before the next pass reads it.
    return round(combinePass(0, d, sampleSrc(mapPass(0, gs))) * 255.0) / 255.0;
}

// Pass 0's output as the linear filter reads it at GS point p: the four texels around
// the sample, each decided by its own coverage. Texel centres sit at k + 0.5 in the
// physical texture, so a sample at a texel centre reads that texel alone.
vec4 pass0Filtered(vec2 p) {
    ivec2 physical = textureSize(srcTex, 0);
    vec2 texels = (readCoord(p) / params.targetInfo.xy) * vec2(physical) - 0.5;
    ivec2 base = ivec2(floor(texels));
    vec2 f = texels - vec2(base);
    ivec2 last = physical - 1;
    ivec2 a = clamp(base, ivec2(0), last);
    if (f.x < 1e-3 && f.y < 1e-3)
        return pass0Texel(a);
    ivec2 b = clamp(base + 1, ivec2(0), last);
    vec4 top = mix(pass0Texel(a), pass0Texel(ivec2(b.x, a.y)), f.x);
    vec4 bottom = mix(pass0Texel(ivec2(a.x, b.y)), pass0Texel(b), f.x);
    return mix(top, bottom, f.y);
}

void main() {
    float scale = params.targetInfo.z;
    ivec2 host = ivec2(gl_FragCoord.xy);
    vec2 gsPos = vec2(host) / scale;
    vec4 d = texelFetch(srcTex, host, 0);
    if (inRect(0, gsPos)) {
        d = round(combinePass(0, d, sampleSrc(mapPass(0, gsPos))) * 255.0) / 255.0;
    }
    if (params.flags.x >= 2u && inRect(1, gsPos)) {
        d = combinePass(1, d, pass0Filtered(mapPass(1, gsPos)));
    }
    outColor = d;
}
