#version 450

// Expands a 4-bit indexed texture from the CT32 target that drew its nibbles,
// sparing a readback. A PSMT4 page is 128x128 texels in the same 8 KiB as a CT32
// page of 64x32 pixels. `placement` maps a texel of a page to the CT32 pixel
// holding its 32-bit word, and to the byte and nibble inside that word.

layout(set = 2, binding = 0) uniform sampler2D target;
layout(set = 2, binding = 1) uniform sampler2D palette;
// 128x128, one texel per PSMT4 texel of a page: the CT32 pixel holding it in
// R (x) and G (y), and in B the byte of that pixel times two plus the nibble
// (0 for the low nibble, 1 for the high one).
layout(set = 2, binding = 2) uniform sampler2D placement;
layout(set = 3, binding = 0) uniform Index4Params {
    // x: texture base page, y: texture pages per row,
    // z: target base page, w: target pages per row | resolution scale << 16
    uvec4 pages;
} params;
layout(location = 0) out vec4 outColor;

uvec4 bytesAt(sampler2D source, ivec2 position) {
    return uvec4(round(texelFetch(source, position, 0) * 255.0));
}

void main() {
    uvec2 p = uvec2(gl_FragCoord.xy);
    uint page = (params.pages.x + (p.y >> 7u) * params.pages.y + (p.x >> 7u)) & 511u;
    uint relative = (page + 512u - params.pages.z) & 511u;
    uint pagesPerRow = params.pages.w & 65535u;
    // An upscaled target is read at each GS pixel's sample point, the first
    // physical pixel of its block.
    uint scale = max(params.pages.w >> 16u, 1u);
    uvec2 origin = uvec2((relative % pagesPerRow) * 64u, (relative / pagesPerRow) * 32u);
    uvec4 place = bytesAt(placement, ivec2(p & uvec2(127u, 127u)));
    uvec4 pixel = bytesAt(target, ivec2((origin + place.xy) * scale));
    uint byteValue = pixel[place.z >> 1u];
    uint index = (byteValue >> ((place.z & 1u) * 4u)) & 15u;
    outColor = texelFetch(palette, ivec2(index, 0), 0);
}
