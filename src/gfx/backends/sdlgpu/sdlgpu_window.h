// What the SDL GPU backend does with a window it owns: how the game picture
// is fitted into it, and the hook that draws an overlay on top.
#pragma once

#include <SDL3/SDL.h>

#include <cstdint>
#include <functional>
#include <vector>

namespace dq8::gfx {

enum class SdlGpuAspect : uint8_t {
    Auto,     // the game's own Screen Size option: 4:3 or 16:9
    Standard, // 4:3, as on a television
    Wide,     // 16:9
    Native,   // square pixels, the framebuffer's own shape
    Stretch,  // fill the window
};

enum class SdlGpuFilter : uint8_t {
    Sharp,   // nearest to a whole multiple, then smooth to the final size
    Smooth,  // bilinear
    Nearest, // nearest neighbour
};

// The filter for 2D sprites (text, portraits) drawn at 2x or more.
enum class SdlGpuSmooth2d : uint8_t {
    Off,          // point sampling, as the PS2
    Bicubic,      // Catmull-Rom over the texels
    BicubicSharp, // Catmull-Rom with a narrower edge
    Mmpx,         // MMPX pixel-art scaler
    ScaleFx,      // ScaleFX edge scaler
};

// Real-time video enhancement level (0 = off, 4 = Anime4K Restore + 4x CNN).
enum class SdlGpuVideoQuality : uint8_t {
    Off = 0,
    Low = 1,    // Smooth deblock + FSR1 EASU (2x) + RCAS denoise
    Medium = 2, // Anime4K Restore CNN L (1x) + FSR1 EASU (2x) + RCAS denoise
    High = 3,   // Anime4K Restore CNN L (1x) + Anime4K Upscale CNN x2 L (2x) + light RCAS
    Ultra = 4,  // Anime4K Restore CNN L (1x) + Upscale CNN x2 L twice (4x) + light RCAS
};

// The anisotropic filter level: how many samples a texture takes along its steep axis.
// Off takes none, as the PS2 did.
enum class SdlGpuAnisotropy : uint8_t {
    Off,
    X2,
    X4,
    X8,
    X16,
};

// The CRT look drawn over the picture; see sdlgpu_crt.h.
enum class SdlGpuCrtFilter : uint8_t {
    Off,
    Scanlines,
    Mattias,
    Hyllian,
    NewPixie,
    Consumer,
};

struct SdlGpuCrtOptions {
    SdlGpuCrtFilter filter = SdlGpuCrtFilter::Off;
    int scanlines = 100;  // percent, 0..200; 100 is the filter's own depth
    int brightness = 100; // percent, 50..150, in linear light
    int curvature = 50;   // percent, 0..100; 50 is the original's preset, 0 is flat
    int lines = 224;      // 144..480; the picture's virtual line count
    bool animation = false;
    bool operator==(const SdlGpuCrtOptions &) const = default;
};

struct SdlGpuDisplayOptions {
    SdlGpuAspect aspect = SdlGpuAspect::Auto;
    SdlGpuFilter filter = SdlGpuFilter::Sharp;
    // Sharpens textures seen at a steep angle. Off is the PS2's own texture sampling.
    SdlGpuAnisotropy anisotropy = SdlGpuAnisotropy::Off;
    // Whole multiples of the picture's height, so scanlines stay even.
    bool integerScale = false;
    SDL_GPUPresentMode presentMode = SDL_GPU_PRESENTMODE_VSYNC;
    // Shows both display circuits at one origin, which leaves DQ8's one-line
    // deflicker blend a no-op. Off is the PS2's own picture.
    bool removeLineBlend = false;
    // Averages source pixels when shrinking the picture, instead of point sampling.
    bool areaDownscale = false;
    // Smooths 2D text and portraits (sprites read point-sampled), and enhances the videos.
    SdlGpuSmooth2d smooth2d = SdlGpuSmooth2d::Off;
    SdlGpuVideoQuality videoQuality = SdlGpuVideoQuality::Off;
    // Plays external HD replacement videos from mods/movies/ when available.
    bool hdMovies = true;
    // Re-renders the game's text atlas at 4x texel density from a system font
    // (gs_hd_font.h). Only known atlases are replaced; off is the PS2's own art.
    bool hdFont = false;
    // Draws the regions of the cached textures that an HD texture pack replaces
    // (sdlgpu_texpack.h) at a higher texel density. Needs a pack folder; off is the PS2's art.
    bool hdTextures = false;
    // Cuts the game's one-pixel black frame from each side of the picture (at the internal
    // scale) and stretches the rest over the same rectangle. Off is the PS2's own picture.
    bool hideEdgeBorder = false;
    // The CRT look over the scaled picture. Off is the PS2's own picture.
    SdlGpuCrtOptions crt;
    bool operator==(const SdlGpuDisplayOptions &) const = default;
};

struct SdlGpuRect {
    uint32_t x = 0u, y = 0u, width = 0u, height = 0u;
    bool operator==(const SdlGpuRect &) const = default;
};

// Where the game picture goes in a window of the given size. gameWidescreen
// is the game's own setting for Auto: 1 for 16:9, 0 for 4:3, -1 unknown.
SdlGpuRect sdlGpuDisplayRect(const SdlGpuDisplayOptions &options, uint32_t sourceWidth,
                             uint32_t sourceHeight, uint32_t windowWidth, uint32_t windowHeight,
                             int gameWidescreen);
// The aspect ratio the picture is shown at, before fitting.
double sdlGpuDisplayAspect(const SdlGpuDisplayOptions &options, uint32_t sourceWidth,
                           uint32_t sourceHeight, uint32_t windowWidth, uint32_t windowHeight,
                           int gameWidescreen);

// Drawn over the game in the window. Every call comes from the thread that
// owns the window.
class SdlGpuOverlay {
public:
    virtual ~SdlGpuOverlay() = default;
    // True when the event is the overlay's own; the game does not see it.
    virtual bool handleEvent(const SDL_Event &event) = 0;
    // Records the overlay into `target`, which already holds the game picture.
    virtual void render(SDL_GPUCommandBuffer *commands, SDL_GPUTexture *target, uint32_t width,
                        uint32_t height) = 0;
    // True while the overlay needs frames even when the game shows none.
    virtual bool wantsFrames() = 0;
    // True while the game must read an idle pad.
    virtual bool capturesInput() const = 0;
};

struct SdlGpuCapture {
    std::vector<uint8_t> rgba;
    uint32_t width = 0u;
    uint32_t height = 0u;
};
using SdlGpuCaptureCallback = std::function<void(SdlGpuCapture capture)>;

// Gives a window the project's icon where it has to come from the window, as
// on Linux. Windows and macOS already show the executable's or the bundle's.
void setWindowIcon(SDL_Window *window);

} // namespace dq8::gfx
