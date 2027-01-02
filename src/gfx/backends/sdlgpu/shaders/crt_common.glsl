// Shared by the CRT filters (gs_crt_*.frag). Each filter declares its own
// samplers: slot 0 is the picture, and slot 1 is what that filter reads besides
// it (see sdlgpu_crt.cpp). Colours are encoded for the screen, as the picture is.
// SDL3 GPU: fragment uniforms are set 3.

const int kTaps = 8;
const float kTau = 6.28318530718;

layout(location = 0) out vec4 outColor;

layout(std140, set = 3, binding = 0) uniform CrtParams {
    vec4 size;  // W, H, 1/W, 1/H of the picture
    vec4 tube;  // L lines, L*W/H columns, H/1080, mask cell in pixels
    vec4 look;  // scanlines, brightness, curvature (1 is the original), seconds
    vec4 extra; // animation: 0 or 1
} crt;

// Sample position of tap i, in lines from the pixel centre.
float tap(int i) { return (float(i) + 0.5) / float(kTaps) - 0.5; }

// Lines per output pixel. Needs derivatives, so call it outside branches.
float linesPerPixel(float phase) { return clamp(fwidth(phase), 1e-4, 1.0); }

// Line contrast: 1 with 3 or more pixels per line, 0 at 2 or fewer, times the
// scanline setting.
float contrast(float w) { return crt.look.x * clamp(1.0 / w - 2.0, 0.0, 1.0); }

// Mask cell index in whole picture pixels, so the mask does not beat with it.
float cell(float period) { return mod(floor(gl_FragCoord.x / crt.tube.w), period); }

vec3 encode(vec3 c) { return pow(clamp(c, 0.0, 1.0), vec3(1.0 / 2.2)); }

// 1 inside a rounded rectangle with the given corner radius (a fraction of the
// height), with a one-pixel edge. uv is in picture coordinates.
float inside(vec2 uv, float radius) {
    vec2 a = vec2(crt.size.x * crt.size.w, 1.0);
    vec2 d = abs(uv - 0.5) * a - (0.5 * a - radius);
    float o = length(max(d, vec2(0.0))) + min(max(d.x, d.y), 0.0) - radius;
    return clamp(0.5 - o * crt.size.y, 0.0, 1.0);
}
