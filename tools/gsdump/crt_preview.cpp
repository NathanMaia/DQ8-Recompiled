// dq8-crt-preview: renders the CRT filters offline, to look at them.
//   dq8-crt-preview --out DIR [--in FILE] [--filter all|scanlines|mattias|hyllian|newpixie|consumer]
//                   [--sizes WxH[,WxH...]] [--lines N] [--curvature N] [--scanlines N]
//                   [--brightness N] [--animation] [--time S] [--bench N]
// --in reads a .raw32 (dq8-gs-trace-replay with DQ8_GFX_REPLAY_SCALE=4), a .png
// or a .bmp. Without it a built-in 512x448 scene is drawn. The picture is
// stretched to each size, which is the rect the aspect setting gives in game.
// DIR gets <filter>-WxH.png for each size, sheet-<filter>.png with the same
// region of every size at one physical height, and for Mattias the original at
// 1920x1080 from crt_reference.h (258 lines, curvature 50; --lines and the
// others do not apply to it). --bench N prints the mean time of N renders.
#include "crt_reference.h"
#include "gfx/backends/sdlgpu/sdlgpu_crt.h"
#include "gfx/backends/sdlgpu/sdlgpu_device.h"
#include "gfx/gsdump/gs_frame_image.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

using namespace dq8::gfx;

namespace {

struct Size {
    uint32_t width;
    uint32_t height;
};

struct Options {
    std::string in;
    std::string out;
    std::string filter = "all";
    std::vector<Size> sizes = {{1920, 1080}, {3840, 2160}};
    int lines = 224;
    int curvature = 50;
    int scanlines = 100;
    int brightness = 100;
    bool animation = false;
    double seconds = 0.0;
    int bench = 0;
};

struct NamedFilter {
    const char *name;
    SdlGpuCrtFilter filter;
};

constexpr NamedFilter kFilters[] = {
    {"scanlines", SdlGpuCrtFilter::Scanlines}, {"mattias", SdlGpuCrtFilter::Mattias},
    {"hyllian", SdlGpuCrtFilter::Hyllian},     {"newpixie", SdlGpuCrtFilter::NewPixie},
    {"consumer", SdlGpuCrtFilter::Consumer},
};

// Height of the sheet tiles: 40% of 1080, the region's height at 1080p.
constexpr uint32_t kTileHeight = 432;
constexpr uint32_t kGutter = 8;

void usage() {
    std::fprintf(stderr,
                 "usage: dq8-crt-preview --out DIR [--in FILE.{raw32,png,bmp}]\n"
                 "       [--filter all|scanlines|mattias|hyllian|newpixie|consumer]\n"
                 "       [--sizes WxH[,WxH...]] [--lines N] [--curvature N] [--scanlines N]\n"
                 "       [--brightness N] [--animation] [--time S] [--bench N]\n");
}

bool parseNumber(const std::string &text, double &value) {
    char *end = nullptr;
    value = std::strtod(text.c_str(), &end);
    return !text.empty() && end && *end == '\0';
}

bool parseSizes(const std::string &text, std::vector<Size> &sizes) {
    sizes.clear();
    size_t start = 0;
    while (start <= text.size()) {
        size_t comma = text.find(',', start);
        if (comma == std::string::npos)
            comma = text.size();
        const std::string item = text.substr(start, comma - start);
        unsigned width = 0;
        unsigned height = 0;
        char extra = 0;
        if (item.find_first_not_of("0123456789x") != std::string::npos)
            return false;
        if (std::sscanf(item.c_str(), "%ux%u%c", &width, &height, &extra) != 2 || width == 0 ||
            height == 0 || width > 16384 || height > 16384)
            return false;
        sizes.push_back({width, height});
        start = comma + 1;
    }
    return !sizes.empty();
}

bool parseArgs(int argc, char **argv, Options &options) {
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        std::string value;
        double number = 0.0;
        const auto next = [&](std::string &target) {
            if (i + 1 >= argc)
                return false;
            target = argv[++i];
            return true;
        };
        if (arg == "--animation") {
            options.animation = true;
        } else if (arg == "--in" && next(value)) {
            options.in = value;
        } else if (arg == "--out" && next(value)) {
            options.out = value;
        } else if (arg == "--filter" && next(value)) {
            options.filter = value;
        } else if (arg == "--sizes" && next(value)) {
            if (!parseSizes(value, options.sizes))
                return false;
        } else if (arg == "--lines" && next(value) && parseNumber(value, number)) {
            options.lines = static_cast<int>(number);
        } else if (arg == "--curvature" && next(value) && parseNumber(value, number)) {
            options.curvature = static_cast<int>(number);
        } else if (arg == "--scanlines" && next(value) && parseNumber(value, number)) {
            options.scanlines = static_cast<int>(number);
        } else if (arg == "--brightness" && next(value) && parseNumber(value, number)) {
            options.brightness = static_cast<int>(number);
        } else if (arg == "--time" && next(value) && parseNumber(value, number)) {
            options.seconds = number;
        } else if (arg == "--bench" && next(value) && parseNumber(value, number)) {
            options.bench = static_cast<int>(number);
        } else {
            return false;
        }
    }
    return true;
}

// The filters to run: one, or all five.
std::vector<const NamedFilter *> selectFilters(const std::string &name) {
    std::vector<const NamedFilter *> out;
    for (const NamedFilter &filter : kFilters)
        if (name == "all" || name == filter.name)
            out.push_back(&filter);
    return out;
}

// A 512x448 scene, the PS2's frame size: sky, a sun, hills, a checkered floor,
// a window with text-like lines and a strip of saturated colours.
FrameImage builtInScene() {
    FrameImage image;
    image.resize(512, 448);
    static const uint8_t kBars[8][3] = {{255, 255, 255}, {255, 255, 0}, {0, 255, 255}, {0, 255, 0},
                                        {255, 0, 255},   {255, 0, 0},   {0, 0, 255},   {0, 0, 0}};
    for (uint32_t y = 0; y < image.height; ++y)
        for (uint32_t x = 0; x < image.width; ++x) {
            const double sky = y / 300.0;
            double rgb[3] = {60.0 + 140.0 * sky, 90.0 + 120.0 * sky, 170.0 + 60.0 * sky};
            const double hill = 300.0 + 18.0 * std::sin(x * 0.03) + 8.0 * std::sin(x * 0.11);
            if (y > hill)
                rgb[0] = 60.0, rgb[1] = 120.0, rgb[2] = 50.0;
            if (y >= 360) {
                const bool check = (((x / 16) + (y / 16)) & 1u) != 0u;
                rgb[0] = check ? 180.0 : 120.0;
                rgb[1] = check ? 160.0 : 100.0;
                rgb[2] = check ? 120.0 : 80.0;
            }
            if (x >= 300 && x < 460 && y >= 120 && y < 260) {
                rgb[0] = rgb[1] = 30.0;
                rgb[2] = 40.0;
                if (y % 20 >= 6 && y % 20 < 12 && x >= 316 && x < 444)
                    rgb[0] = rgb[1] = 230.0, rgb[2] = 220.0;
            }
            if (y >= 400 && y < 430) {
                const uint8_t *bar = kBars[x * 8 / image.width];
                rgb[0] = bar[0];
                rgb[1] = bar[1];
                rgb[2] = bar[2];
            }
            if (std::hypot(x - 90.0, y - 80.0) < 30.0)
                rgb[0] = 255.0, rgb[1] = 240.0, rgb[2] = 180.0;
            uint8_t *p = image.rgba.data() + (size_t(y) * image.width + x) * 4u;
            for (int c = 0; c < 3; ++c)
                p[c] = static_cast<uint8_t>(std::lround(std::clamp(rgb[c], 0.0, 255.0)));
            p[3] = 255;
        }
    return image;
}

// Reads a .raw32, .png or .bmp picture as RGBA8.
bool loadInput(const std::string &path, FrameImage &image, std::string &error) {
    const std::string extension = std::filesystem::path(path).extension().string();
    if (extension == ".raw32")
        return readRaw32(path, image, error);
    SDL_Surface *surface = nullptr;
    if (extension == ".png")
        surface = SDL_LoadPNG(path.c_str());
    else if (extension == ".bmp")
        surface = SDL_LoadBMP(path.c_str());
    else {
        error = "unknown input type: " + path;
        return false;
    }
    if (!surface) {
        error = "cannot load " + path + ": " + SDL_GetError();
        return false;
    }
    SDL_Surface *rgba = SDL_ConvertSurface(surface, SDL_PIXELFORMAT_RGBA32);
    SDL_DestroySurface(surface);
    if (!rgba) {
        error = std::string("SDL_ConvertSurface: ") + SDL_GetError();
        return false;
    }
    image.resize(static_cast<uint32_t>(rgba->w), static_cast<uint32_t>(rgba->h));
    for (uint32_t y = 0; y < image.height; ++y)
        std::memcpy(image.rgba.data() + size_t(y) * image.width * 4u,
                    static_cast<const uint8_t *>(rgba->pixels) + size_t(y) * rgba->pitch,
                    size_t(image.width) * 4u);
    SDL_DestroySurface(rgba);
    return true;
}

bool savePng(const std::string &path, FrameImage &image, std::string &error) {
    SDL_Surface *surface = SDL_CreateSurfaceFrom(static_cast<int>(image.width),
                                                 static_cast<int>(image.height),
                                                 SDL_PIXELFORMAT_RGBA32, image.rgba.data(),
                                                 static_cast<int>(image.width * 4u));
    if (!surface) {
        error = std::string("SDL_CreateSurfaceFrom: ") + SDL_GetError();
        return false;
    }
    const bool saved = SDL_SavePNG(surface, path.c_str());
    if (!saved)
        error = std::string("SDL_SavePNG: ") + SDL_GetError();
    SDL_DestroySurface(surface);
    return saved;
}

// The same region of a picture, as a tile: the centre 40% of each side, scaled
// to kTileHeight, so each size shows the same physical area.
FrameImage tileOf(const FrameImage &picture) {
    const uint32_t x0 = picture.width * 3 / 10;
    const uint32_t y0 = picture.height * 3 / 10;
    const uint32_t cropWidth = picture.width * 2 / 5;
    const uint32_t cropHeight = picture.height * 2 / 5;
    FrameImage crop;
    crop.resize(cropWidth, cropHeight);
    for (uint32_t y = 0; y < cropHeight; ++y)
        std::memcpy(crop.rgba.data() + size_t(y) * cropWidth * 4u,
                    picture.rgba.data() + (size_t(y0 + y) * picture.width + x0) * 4u,
                    size_t(cropWidth) * 4u);
    FrameImage tile;
    resampleTo(crop, static_cast<uint32_t>(std::lround(double(cropWidth) * kTileHeight / cropHeight)),
               kTileHeight, tile);
    return tile;
}

// The tiles side by side on a dark background.
FrameImage composeSheet(const std::vector<FrameImage> &tiles) {
    uint32_t width = kGutter;
    for (const FrameImage &tile : tiles)
        width += tile.width + kGutter;
    FrameImage sheet;
    sheet.resize(width, kTileHeight + 2u * kGutter);
    for (size_t i = 0; i < sheet.rgba.size(); i += 4u) {
        sheet.rgba[i] = sheet.rgba[i + 1] = sheet.rgba[i + 2] = 24u;
        sheet.rgba[i + 3] = 255u;
    }
    uint32_t x = kGutter;
    for (const FrameImage &tile : tiles) {
        for (uint32_t y = 0; y < tile.height; ++y)
            std::memcpy(sheet.rgba.data() + (size_t(y + kGutter) * width + x) * 4u,
                        tile.rgba.data() + size_t(y) * tile.width * 4u, size_t(tile.width) * 4u);
        x += tile.width + kGutter;
    }
    return sheet;
}

// ---- GPU -------------------------------------------------------------------

SDL_GPUTexture *makeTexture(SDL_GPUDevice *gpu, uint32_t width, uint32_t height,
                            SDL_GPUTextureUsageFlags usage) {
    SDL_GPUTextureCreateInfo info{};
    info.type = SDL_GPU_TEXTURETYPE_2D;
    info.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    info.usage = usage;
    info.width = width;
    info.height = height;
    info.layer_count_or_depth = 1u;
    info.num_levels = 1u;
    return SDL_CreateGPUTexture(gpu, &info);
}

// Copies the picture into `texture` and waits until the GPU is idle.
bool uploadPicture(SdlGpuDevice &device, SDL_GPUTexture *texture, const FrameImage &picture,
                   std::string &error) {
    SDL_GPUDevice *gpu = device.handle();
    SDL_GPUTransferBufferCreateInfo bufferInfo{};
    bufferInfo.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
    bufferInfo.size = static_cast<uint32_t>(picture.rgba.size());
    SDL_GPUTransferBuffer *staging = SDL_CreateGPUTransferBuffer(gpu, &bufferInfo);
    if (!staging) {
        error = std::string("SDL_CreateGPUTransferBuffer: ") + SDL_GetError();
        return false;
    }
    bool ok = false;
    void *mapped = SDL_MapGPUTransferBuffer(gpu, staging, false);
    if (mapped) {
        std::memcpy(mapped, picture.rgba.data(), picture.rgba.size());
        SDL_UnmapGPUTransferBuffer(gpu, staging);
        SDL_GPUCommandBuffer *commands = SDL_AcquireGPUCommandBuffer(gpu);
        if (commands) {
            SDL_GPUCopyPass *copy = SDL_BeginGPUCopyPass(commands);
            SDL_GPUTextureTransferInfo from{};
            from.transfer_buffer = staging;
            from.pixels_per_row = picture.width;
            from.rows_per_layer = picture.height;
            SDL_GPUTextureRegion to{};
            to.texture = texture;
            to.w = picture.width;
            to.h = picture.height;
            to.d = 1u;
            SDL_UploadToGPUTexture(copy, &from, &to, false);
            SDL_EndGPUCopyPass(copy);
            ok = SDL_SubmitGPUCommandBuffer(commands);
            if (ok)
                SDL_WaitForGPUIdle(gpu);
        }
    }
    if (!ok)
        error = std::string("upload: ") + SDL_GetError();
    SDL_ReleaseGPUTransferBuffer(gpu, staging);
    return ok;
}

// Owns the two textures of one render.
struct Targets {
    SDL_GPUDevice *device = nullptr;
    SDL_GPUTexture *source = nullptr;
    SDL_GPUTexture *target = nullptr;

    ~Targets() {
        if (source)
            SDL_ReleaseGPUTexture(device, source);
        if (target)
            SDL_ReleaseGPUTexture(device, target);
    }
};

bool makeTargets(SdlGpuDevice &device, const FrameImage &picture, Targets &targets,
                 std::string &error) {
    targets.device = device.handle();
    targets.source = makeTexture(targets.device, picture.width, picture.height, SDL_GPU_TEXTUREUSAGE_SAMPLER);
    targets.target = makeTexture(targets.device, picture.width, picture.height,
                                 SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER);
    if (!targets.source || !targets.target) {
        error = std::string("SDL_CreateGPUTexture: ") + SDL_GetError();
        return false;
    }
    return uploadPicture(device, targets.source, picture, error);
}

// Filters one picture and returns the RGBA result.
bool filterPicture(SdlGpuDevice &device, SdlGpuCrt &crt, const FrameImage &picture,
                   const SdlGpuCrtOptions &options, double seconds, std::vector<uint8_t> &out,
                   std::string &error) {
    Targets targets;
    if (!makeTargets(device, picture, targets, error))
        return false;
    SDL_GPUCommandBuffer *commands = SDL_AcquireGPUCommandBuffer(device.handle());
    if (!commands) {
        error = std::string("SDL_AcquireGPUCommandBuffer: ") + SDL_GetError();
        return false;
    }
    if (!crt.render(commands, targets.source, targets.target, picture.width, picture.height, options,
                    seconds, error)) {
        SDL_CancelGPUCommandBuffer(commands);
        return false;
    }
    if (!SDL_SubmitGPUCommandBuffer(commands)) {
        error = std::string("SDL_SubmitGPUCommandBuffer: ") + SDL_GetError();
        return false;
    }
    return device.downloadTexture(targets.target, picture.width, picture.height, out, error);
}

// Mean milliseconds of one render, each run waited on with a fence.
bool benchPicture(SdlGpuDevice &device, SdlGpuCrt &crt, const FrameImage &picture,
                  const SdlGpuCrtOptions &options, int runs, double &milliseconds, std::string &error) {
    Targets targets;
    if (!makeTargets(device, picture, targets, error))
        return false;
    SDL_GPUDevice *gpu = device.handle();
    const auto once = [&]() {
        SDL_GPUCommandBuffer *commands = SDL_AcquireGPUCommandBuffer(gpu);
        if (!commands)
            return false;
        if (!crt.render(commands, targets.source, targets.target, picture.width, picture.height, options,
                        0.0, error)) {
            SDL_CancelGPUCommandBuffer(commands);
            return false;
        }
        SDL_GPUFence *fence = SDL_SubmitGPUCommandBufferAndAcquireFence(commands);
        if (!fence)
            return false;
        SDL_GPUFence *fences[] = {fence};
        const bool waited = SDL_WaitForGPUFences(gpu, true, fences, 1u);
        SDL_ReleaseGPUFence(gpu, fence);
        return waited;
    };
    for (int i = 0; i < 3; ++i)
        if (!once())
            return false;
    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < runs; ++i)
        if (!once())
            return false;
    const std::chrono::duration<double, std::milli> elapsed = std::chrono::steady_clock::now() - start;
    milliseconds = elapsed.count() / runs;
    return true;
}

// ---- Run -------------------------------------------------------------------

std::filesystem::path outputPath(const Options &options, const std::string &name) {
    return std::filesystem::path(options.out) / name;
}

int run(SdlGpuDevice &device, const FrameImage &source, const Options &options,
        const std::vector<const NamedFilter *> &filters) {
    SdlGpuCrt crt(device);
    std::string error;
    std::printf("driver %s, input %ux%u\n", device.driverName().c_str(), source.width, source.height);
    for (const NamedFilter *named : filters) {
        SdlGpuCrtOptions crtOptions;
        crtOptions.filter = named->filter;
        crtOptions.lines = options.lines;
        crtOptions.curvature = options.curvature;
        crtOptions.scanlines = options.scanlines;
        crtOptions.brightness = options.brightness;
        crtOptions.animation = options.animation;
        std::vector<FrameImage> tiles;

        if (named->filter == SdlGpuCrtFilter::Mattias) {
            FrameImage picture;
            resampleTo(source, 1920, 1080, picture);
            crt_reference::Picture reference{1920, 1080, picture.rgba.data()};
            crt_reference::MattiasOptions original;
            original.seconds = options.seconds;
            FrameImage frame;
            frame.resize(1920, 1080);
            frame.rgba = crt_reference::mattiasFrame(reference, original);
            const std::filesystem::path path = outputPath(options, "mattias-original-1920x1080.png");
            if (!savePng(path.string(), frame, error)) {
                std::fprintf(stderr, "FAIL %s: %s\n", path.string().c_str(), error.c_str());
                return 1;
            }
            std::printf("wrote %s (CPU reference)\n", path.string().c_str());
            tiles.push_back(tileOf(frame));
        }

        for (const Size size : options.sizes) {
            FrameImage picture;
            resampleTo(source, size.width, size.height, picture);
            FrameImage frame;
            frame.resize(size.width, size.height);
            if (!filterPicture(device, crt, picture, crtOptions, options.seconds, frame.rgba, error)) {
                std::fprintf(stderr, "FAIL %s %ux%u: %s\n", named->name, size.width, size.height, error.c_str());
                return 1;
            }
            const std::filesystem::path path = outputPath(
                options, std::string(named->name) + "-" + std::to_string(size.width) + "x" +
                             std::to_string(size.height) + ".png");
            if (!savePng(path.string(), frame, error)) {
                std::fprintf(stderr, "FAIL %s: %s\n", path.string().c_str(), error.c_str());
                return 1;
            }
            std::printf("wrote %s\n", path.string().c_str());
            tiles.push_back(tileOf(frame));
            if (options.bench > 0) {
                double milliseconds = 0.0;
                if (!benchPicture(device, crt, picture, crtOptions, options.bench, milliseconds, error)) {
                    std::fprintf(stderr, "FAIL bench %s %ux%u: %s\n", named->name, size.width, size.height,
                                 error.c_str());
                    return 1;
                }
                std::printf("bench %s %ux%u: %.3f ms (mean of %d, fenced)\n", named->name, size.width,
                            size.height, milliseconds, options.bench);
            }
        }

        FrameImage sheet = composeSheet(tiles);
        const std::filesystem::path path = outputPath(options, std::string("sheet-") + named->name + ".png");
        if (!savePng(path.string(), sheet, error)) {
            std::fprintf(stderr, "FAIL %s: %s\n", path.string().c_str(), error.c_str());
            return 1;
        }
        std::printf("wrote %s\n", path.string().c_str());
    }
    return 0;
}

} // namespace

int main(int argc, char **argv) {
    Options options;
    if (!parseArgs(argc, argv, options) || options.out.empty()) {
        usage();
        return 2;
    }
    const std::vector<const NamedFilter *> filters = selectFilters(options.filter);
    if (filters.empty()) {
        usage();
        return 2;
    }
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        std::fprintf(stderr, "SDL_Init: %s\n", SDL_GetError());
        return 1;
    }
    int result = 1;
    {
        SdlGpuDevice device;
        std::string error;
        if (!device.create(error)) {
            std::fprintf(stderr, "no GPU device: %s\n", error.c_str());
        } else {
            FrameImage source;
            bool loaded = true;
            if (options.in.empty())
                source = builtInScene();
            else
                loaded = loadInput(options.in, source, error);
            if (!loaded)
                std::fprintf(stderr, "%s\n", error.c_str());
            std::error_code ec;
            std::filesystem::create_directories(options.out, ec);
            if (loaded && !source.empty() && !ec)
                result = run(device, source, options, filters);
            else if (ec)
                std::fprintf(stderr, "cannot create %s: %s\n", options.out.c_str(), ec.message().c_str());
        }
    }
    SDL_Quit();
    return result;
}
