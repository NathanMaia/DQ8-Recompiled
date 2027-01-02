// Checks the CRT filters of SdlGpuCrt, one CTest per filter:
//   dq8-crt-tests <scanlines|mattias|hyllian|newpixie|consumer>
// Items 1 to 7 of section 5 of the CRT plan. An item a filter does not have is
// printed as skipped. Exit 77 when no GPU device is available.
// Headless: the device needs SDL_VIDEODRIVER=offscreen, as the other GPU tests.
#include "crt_reference.h"
#include "gfx/backends/sdlgpu/sdlgpu_crt.h"
#include "gfx/backends/sdlgpu/sdlgpu_device.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

using namespace dq8::gfx;

namespace {

using Rgba = std::vector<uint8_t>;

struct Size {
    uint32_t width;
    uint32_t height;
};

// 4:3 and 16:9 at 720p, 1080p, 1440p and 4K.
constexpr Size kSizes[] = {{960, 720},   {1280, 720},  {1440, 1080}, {1920, 1080},
                           {1920, 1440}, {2560, 1440}, {2880, 2160}, {3840, 2160}};
constexpr size_t kReferenceSize = 3; // 1920x1080, the base of item 2
constexpr uint32_t kLineCounts[] = {160, 224, 240};
constexpr uint32_t kDefaultLines = 224;

// Item 2: against 1920x1080.
constexpr double kAmplitudeTolerance = 0.15;
constexpr double kBrightnessTolerance = 0.03;
constexpr double kMinLineAmplitude = 0.01; // the reference must show lines at all
// Item 3: largest vertical component from 8 to L/2, relative to the mean, on the
// Hann-tapered profile. The default line count is held to the tight limit. Others
// can land on a short repeating row pattern, where the rounding of an 8-bit output
// alone leaves a small component.
constexpr double moireLimit(uint32_t lines) { return lines == 224u ? 0.005 : 0.015; }
// Item 4: Mattias against crt_reference.h, in 8-bit steps.
constexpr double kMeanErrorLimit = 2.0;
constexpr double kP99ErrorLimit = 8.0;
// Item 5: the period the animation clock wraps at (SdlGpuCrt::uniforms).
constexpr double kAnimationPeriod = 603.1857894892403;
// Item 6: a 2 px bar, in pixels.
constexpr uint32_t kBarWidthLimit = 4;
// Aliasing: the amplitude at L=224 of 720p over 4K, for the pairs in checkAliasing.
constexpr double kAliasingLimit = 0.93;
// Density: the largest vertical component from 8 to H/2 at 384 and 480 lines.
constexpr double kDensityLimit = 0.005;

struct FilterCase {
    const char *name;
    SdlGpuCrtFilter filter;
    bool grey192;   // item 3 also at grey 192
    bool animated;  // item 5: the output must change with time
    bool mattias;   // item 4
    bool sharpness; // item 6
    bool mask;      // the mask cell (every filter but scanlines)
};

constexpr FilterCase kFilters[] = {
    {"scanlines", SdlGpuCrtFilter::Scanlines, true, true, false, true, false},
    {"mattias", SdlGpuCrtFilter::Mattias, false, true, true, false, true},
    {"hyllian", SdlGpuCrtFilter::Hyllian, true, false, false, true, true},
    {"newpixie", SdlGpuCrtFilter::NewPixie, false, true, false, false, true},
    {"consumer", SdlGpuCrtFilter::Consumer, true, false, false, false, true},
};

const FilterCase *findFilter(const char *name) {
    for (const FilterCase &filter : kFilters)
        if (std::strcmp(filter.name, name) == 0)
            return &filter;
    return nullptr;
}

int g_failures = 0;

std::string format(const char *pattern, ...) {
    char buffer[768];
    va_list args;
    va_start(args, pattern);
    std::vsnprintf(buffer, sizeof buffer, pattern, args);
    va_end(args);
    return buffer;
}

void report(bool ok, const std::string &line) {
    if (ok) {
        std::printf("ok   %s\n", line.c_str());
    } else {
        std::fprintf(stderr, "FAIL %s\n", line.c_str());
        ++g_failures;
    }
}

void skip(const char *item, const char *why) { std::printf("skip %s: %s\n", item, why); }

SdlGpuCrtOptions optionsFor(const FilterCase &filter, uint32_t lines, int scanlines, int curvature) {
    SdlGpuCrtOptions options;
    options.filter = filter.filter;
    options.lines = static_cast<int>(lines);
    options.scanlines = scanlines;
    options.curvature = curvature;
    return options;
}

// `count` texels of one colour, A = 255.
Rgba solid(size_t count, uint8_t r, uint8_t g, uint8_t b) {
    Rgba out(count * 4u);
    for (size_t i = 0; i < count; ++i) {
        out[i * 4u + 0u] = r;
        out[i * 4u + 1u] = g;
        out[i * 4u + 2u] = b;
        out[i * 4u + 3u] = 255u;
    }
    return out;
}

// Gradients, a 32 px checker for the blur and ghost edges, a 48 px inversion of R and G
// for the colour shifts, and a bright disc.
Rgba testPicture(uint32_t width, uint32_t height) {
    Rgba out(size_t(width) * height * 4u);
    for (uint32_t y = 0; y < height; ++y)
        for (uint32_t x = 0; x < width; ++x) {
            const double u = (x + 0.5) / width;
            const double v = (y + 0.5) / height;
            const double dx = (x + 0.5 - width / 2.0) / height;
            const double dy = (y + 0.5 - height / 2.0) / height;
            const bool disc = dx * dx + dy * dy < 0.04;
            const bool checker = (((x / 32) + (y / 32)) & 1u) != 0u;
            uint8_t *p = out.data() + (size_t(y) * width + x) * 4u;
            p[0] = disc ? 250 : static_cast<uint8_t>(std::lround(255.0 * u));
            p[1] = disc ? 250 : static_cast<uint8_t>(std::lround(255.0 * v));
            p[2] = disc ? 230 : (checker ? 210 : 30);
            // Outside the disc, every other 48 px cell has R and G inverted.
            if (!disc && ((((x / 48) + (y / 48)) & 1u) != 0u)) {
                p[0] = 255 - p[0];
                p[1] = 255 - p[1];
            }
            p[3] = 255;
        }
    return out;
}

// Black, with a 2 px white bar on the middle columns.
Rgba barPicture(uint32_t width, uint32_t height) {
    Rgba out = solid(size_t(width) * height, 0, 0, 0);
    for (uint32_t y = 0; y < height; ++y)
        for (uint32_t x = width / 2 - 1; x <= width / 2; ++x) {
            uint8_t *p = out.data() + (size_t(y) * width + x) * 4u;
            p[0] = p[1] = p[2] = 255;
        }
    return out;
}

size_t countDifferent(const Rgba &a, const Rgba &b) {
    if (a.size() != b.size())
        return std::max(a.size(), b.size());
    size_t count = 0;
    for (size_t i = 0; i < a.size(); ++i)
        if (a[i] != b[i])
            ++count;
    return count;
}

// ---- GPU plumbing ----------------------------------------------------------

SDL_GPUTexture *createTexture(SDL_GPUDevice *device, uint32_t width, uint32_t height,
                              SDL_GPUTextureUsageFlags usage) {
    SDL_GPUTextureCreateInfo info{};
    info.type = SDL_GPU_TEXTURETYPE_2D;
    info.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    info.usage = usage;
    info.width = width;
    info.height = height;
    info.layer_count_or_depth = 1u;
    info.num_levels = 1u;
    return SDL_CreateGPUTexture(device, &info);
}

// The textures of one render. Freed on every return path.
struct Textures {
    SDL_GPUDevice *device = nullptr;
    SDL_GPUTexture *picture = nullptr;
    SDL_GPUTexture *destination = nullptr;

    ~Textures() {
        if (picture)
            SDL_ReleaseGPUTexture(device, picture);
        if (destination)
            SDL_ReleaseGPUTexture(device, destination);
    }
};

struct TransferBuffer {
    SDL_GPUDevice *device = nullptr;
    SDL_GPUTransferBuffer *buffer = nullptr;

    ~TransferBuffer() {
        if (buffer)
            SDL_ReleaseGPUTransferBuffer(device, buffer);
    }
};

// Copies `pixels` into `texture` and waits until the GPU is idle.
bool upload(SdlGpuDevice &device, SDL_GPUTexture *texture, const Rgba &pixels, uint32_t width,
            uint32_t height, std::string &error) {
    SDL_GPUDevice *gpu = device.handle();
    SDL_GPUTransferBufferCreateInfo bufferInfo{};
    bufferInfo.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
    bufferInfo.size = static_cast<uint32_t>(pixels.size());
    TransferBuffer staging{gpu, SDL_CreateGPUTransferBuffer(gpu, &bufferInfo)};
    if (!staging.buffer) {
        error = std::string("SDL_CreateGPUTransferBuffer: ") + SDL_GetError();
        return false;
    }
    void *mapped = SDL_MapGPUTransferBuffer(gpu, staging.buffer, false);
    if (!mapped) {
        error = std::string("SDL_MapGPUTransferBuffer: ") + SDL_GetError();
        return false;
    }
    std::memcpy(mapped, pixels.data(), pixels.size());
    SDL_UnmapGPUTransferBuffer(gpu, staging.buffer);
    SDL_GPUCommandBuffer *commands = SDL_AcquireGPUCommandBuffer(gpu);
    if (!commands) {
        error = std::string("SDL_AcquireGPUCommandBuffer: ") + SDL_GetError();
        return false;
    }
    SDL_GPUCopyPass *copy = SDL_BeginGPUCopyPass(commands);
    SDL_GPUTextureTransferInfo from{};
    from.transfer_buffer = staging.buffer;
    from.pixels_per_row = width;
    from.rows_per_layer = height;
    SDL_GPUTextureRegion to{};
    to.texture = texture;
    to.w = width;
    to.h = height;
    to.d = 1u;
    SDL_UploadToGPUTexture(copy, &from, &to, false);
    SDL_EndGPUCopyPass(copy);
    if (!SDL_SubmitGPUCommandBuffer(commands)) {
        error = std::string("SDL_SubmitGPUCommandBuffer: ") + SDL_GetError();
        return false;
    }
    SDL_WaitForGPUIdle(gpu);
    return true;
}

// Clears `texture` to `color` and waits until the GPU is idle.
bool fill(SdlGpuDevice &device, SDL_GPUTexture *texture, SDL_FColor color, std::string &error) {
    SDL_GPUDevice *gpu = device.handle();
    SDL_GPUCommandBuffer *commands = SDL_AcquireGPUCommandBuffer(gpu);
    if (!commands) {
        error = std::string("SDL_AcquireGPUCommandBuffer: ") + SDL_GetError();
        return false;
    }
    SDL_GPUColorTargetInfo target{};
    target.texture = texture;
    target.clear_color = color;
    target.load_op = SDL_GPU_LOADOP_CLEAR;
    target.store_op = SDL_GPU_STOREOP_STORE;
    SDL_GPURenderPass *pass = SDL_BeginGPURenderPass(commands, &target, 1u, nullptr);
    if (!pass) {
        error = std::string("SDL_BeginGPURenderPass: ") + SDL_GetError();
        SDL_CancelGPUCommandBuffer(commands);
        return false;
    }
    SDL_EndGPURenderPass(pass);
    if (!SDL_SubmitGPUCommandBuffer(commands)) {
        error = std::string("SDL_SubmitGPUCommandBuffer: ") + SDL_GetError();
        return false;
    }
    SDL_WaitForGPUIdle(gpu);
    return true;
}

// Uploads a picture, runs SdlGpuCrt over it and reads the result back.
class Harness {
public:
    explicit Harness(SdlGpuDevice &device) : m_device(device), m_crt(device) {}

    SdlGpuCrt &crt() { return m_crt; }

    bool render(const Rgba &input, uint32_t width, uint32_t height, const SdlGpuCrtOptions &options,
                double seconds, Rgba &out, std::string &error) {
        SDL_GPUDevice *gpu = m_device.handle();
        Textures textures;
        textures.device = gpu;
        textures.picture = createTexture(gpu, width, height, SDL_GPU_TEXTUREUSAGE_SAMPLER);
        textures.destination = createTexture(
            gpu, width, height, SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER);
        if (!textures.picture || !textures.destination) {
            error = std::string("SDL_CreateGPUTexture: ") + SDL_GetError();
            return false;
        }
        if (!upload(m_device, textures.picture, input, width, height, error))
            return false;
        SDL_GPUCommandBuffer *commands = SDL_AcquireGPUCommandBuffer(gpu);
        if (!commands) {
            error = std::string("SDL_AcquireGPUCommandBuffer: ") + SDL_GetError();
            return false;
        }
        if (!m_crt.render(commands, textures.picture, textures.destination, width, height, options,
                          seconds, error)) {
            SDL_CancelGPUCommandBuffer(commands);
            return false;
        }
        if (!SDL_SubmitGPUCommandBuffer(commands)) {
            error = std::string("SDL_SubmitGPUCommandBuffer: ") + SDL_GetError();
            return false;
        }
        // downloadTexture submits after ours and waits for it.
        return m_device.downloadTexture(textures.destination, width, height, out, error);
    }

private:
    SdlGpuDevice &m_device;
    SdlGpuCrt m_crt;
};

// ---- Analysis --------------------------------------------------------------

// Linear light (gamma 2.2) of each row and of the whole picture. A table reads
// the 8-bit values, so no pow() runs per pixel.
struct LinearRows {
    std::vector<double> rows;
    double mean = 0.0;
};

LinearRows linearRows(const Rgba &image, uint32_t width, uint32_t height) {
    static const std::array<double, 256> table = [] {
        std::array<double, 256> values{};
        for (size_t i = 0; i < values.size(); ++i)
            values[i] = std::pow(i / 255.0, 2.2);
        return values;
    }();
    LinearRows out;
    out.rows.resize(height);
    double total = 0.0;
    for (uint32_t y = 0; y < height; ++y) {
        double sum = 0.0;
        const uint8_t *row = image.data() + size_t(y) * width * 4u;
        for (uint32_t x = 0; x < width; ++x) {
            const uint8_t *p = row + size_t(x) * 4u;
            sum += table[p[0]] + table[p[1]] + table[p[2]];
        }
        out.rows[y] = sum / (3.0 * width);
        total += sum;
    }
    out.mean = total / (3.0 * width * height);
    return out;
}

// Mean 8-bit level of each column over all rows (the sharpness profile).
std::vector<double> columnLevels(const Rgba &image, uint32_t width, uint32_t height) {
    std::vector<double> sums(width, 0.0);
    for (uint32_t y = 0; y < height; ++y) {
        const uint8_t *row = image.data() + size_t(y) * width * 4u;
        for (uint32_t x = 0; x < width; ++x)
            sums[x] += row[x * 4u] + row[x * 4u + 1u] + row[x * 4u + 2u];
    }
    for (double &sum : sums)
        sum /= 3.0 * height;
    return sums;
}

// Relative amplitude of the vertical components k = 1..H/2 of `profile`:
// (2/H)|sum p(y) e^(-2 pi i k y / H)| over the mean. A pure cosine of depth d
// reads d. Index 0 stays 0.
std::vector<double> amplitudes(const std::vector<double> &profile) {
    const size_t h = profile.size();
    std::vector<double> out(h / 2 + 1, 0.0);
    double mean = 0.0;
    for (double v : profile)
        mean += v;
    mean /= double(h);
    if (mean <= 0.0)
        return out;
    std::vector<double> cosines(h), sines(h);
    for (size_t m = 0; m < h; ++m) {
        const double angle = 6.28318530718 * double(m) / double(h);
        cosines[m] = std::cos(angle);
        sines[m] = std::sin(angle);
    }
    for (size_t k = 1; k <= h / 2; ++k) {
        double re = 0.0;
        double im = 0.0;
        size_t m = 0; // k * y modulo h
        for (size_t y = 0; y < h; ++y) {
            re += profile[y] * cosines[m];
            im -= profile[y] * sines[m];
            m += k;
            if (m >= h)
                m -= h;
        }
        out[k] = 2.0 * std::hypot(re, im) / (double(h) * mean);
    }
    return out;
}

// The filter's own pattern: filtered rows over unfiltered rows. This cancels
// the brightness, the vignette and the mask of the picture.
std::vector<double> pattern(const LinearRows &filtered, const LinearRows &plain) {
    std::vector<double> out(filtered.rows.size(), 1.0);
    for (size_t y = 0; y < out.size(); ++y)
        if (plain.rows[y] > 0.0)
            out[y] = filtered.rows[y] / plain.rows[y];
    return out;
}

// Hann taper about the weighted mean, so a smooth vignette does not leak into the low bins.
std::vector<double> hannTapered(const std::vector<double> &p) {
    const size_t h = p.size();
    std::vector<double> w(h), out(h);
    double sum = 0.0, weights = 0.0;
    for (size_t y = 0; y < h; ++y) {
        w[y] = 0.5 - 0.5 * std::cos(6.28318530718 * double(y) / double(h));
        sum += w[y] * p[y];
        weights += w[y];
    }
    const double mean = sum / weights;
    for (size_t y = 0; y < h; ++y)
        out[y] = mean + 2.0 * w[y] * (p[y] - mean);
    return out;
}

// One grey at one size, for each line count.
struct SizeSweep {
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<uint32_t> peakBin;     // argmax of the amplitude over k = 32..H/2
    std::vector<double> peakAmplitude; // amplitude at that bin
    std::vector<double> amplitude;     // amplitude at k = lines (items 1 and 2)
    std::vector<double> moire;         // largest component over k = 8..lines/2 (item 3)
    std::vector<uint32_t> moireBin;    // the k of that component
    std::vector<double> brightness;    // mean linear light of the filtered picture (item 2)
};

// All the line counts of one grey at one size. The unfiltered picture (scanlines
// 0) is rendered once and shared by the line counts.
bool sweepGrey(Harness &harness, const FilterCase &filter, uint8_t grey, Size size,
               const std::vector<uint32_t> &lines, SizeSweep &sweep, std::string &error) {
    const Rgba input = solid(size_t(size.width) * size.height, grey, grey, grey);
    Rgba plainImage;
    if (!harness.render(input, size.width, size.height, optionsFor(filter, kDefaultLines, 0, 0), 0.0,
                        plainImage, error))
        return false;
    const LinearRows plain = linearRows(plainImage, size.width, size.height);
    sweep = SizeSweep{};
    sweep.width = size.width;
    sweep.height = size.height;
    for (uint32_t count : lines) {
        Rgba filteredImage;
        if (!harness.render(input, size.width, size.height, optionsFor(filter, count, 100, 0), 0.0,
                            filteredImage, error))
            return false;
        const LinearRows filtered = linearRows(filteredImage, size.width, size.height);
        const std::vector<double> profile = pattern(filtered, plain);
        const std::vector<double> amp = amplitudes(profile);
        uint32_t best = 32;
        for (uint32_t k = 32; k <= size.height / 2; ++k)
            if (amp[k] > amp[best])
                best = k;
        // Item 3 reads the Hann-tapered profile, so the vignette does not leak in.
        const std::vector<double> tapered = amplitudes(hannTapered(profile));
        double moire = 0.0;
        uint32_t moireAt = 8;
        for (uint32_t k = 8; k <= count / 2; ++k)
            if (tapered[k] > moire) {
                moire = tapered[k];
                moireAt = k;
            }
        sweep.peakBin.push_back(best);
        sweep.peakAmplitude.push_back(amp[best]);
        sweep.amplitude.push_back(amp[count]);
        sweep.moire.push_back(moire);
        sweep.moireBin.push_back(moireAt);
        sweep.brightness.push_back(filtered.mean);
    }
    return true;
}

// One grey at every size.
struct GreySweeps {
    uint8_t grey = 0;
    std::vector<uint32_t> lines;
    std::vector<SizeSweep> sizes;
};

bool sweepAllSizes(Harness &harness, const FilterCase &filter, uint8_t grey,
                   const std::vector<uint32_t> &lines, GreySweeps &group, std::string &error) {
    group.grey = grey;
    group.lines = lines;
    group.sizes.assign(std::size(kSizes), SizeSweep{});
    for (size_t i = 0; i < group.sizes.size(); ++i)
        if (!sweepGrey(harness, filter, grey, kSizes[i], lines, group.sizes[i], error))
            return false;
    return true;
}

// ---- Items -----------------------------------------------------------------

// Item 1: the vertical peak between k = 32 and H/2 is exactly the line count.
void checkCount(const std::vector<SizeSweep> &sizes) {
    int cases = 0;
    int bad = 0;
    double weakest = 1e9;
    std::string first;
    for (const SizeSweep &s : sizes)
        for (size_t j = 0; j < s.peakBin.size(); ++j) {
            const uint32_t count = kLineCounts[j];
            ++cases;
            weakest = std::min(weakest, s.amplitude[j]);
            if (s.peakBin[j] != count && bad++ == 0)
                first = format("%ux%u L=%u peak at k=%u (amplitude %.4f)", s.width, s.height, count,
                               s.peakBin[j], s.peakAmplitude[j]);
        }
    if (bad == 0)
        report(true, format("item 1 count: peak at k=L in %d of %d cases, weakest amplitude %.4f",
                            cases, cases, weakest));
    else
        report(false, format("item 1 count: peak off k=L in %d of %d cases; e.g. %s, expected k=L",
                             bad, cases, first.c_str()));
}

// Item 2: same look as 1920x1080, for the amplitude and the mean brightness.
void checkLook(const std::vector<SizeSweep> &sizes) {
    const SizeSweep &ref = sizes[kReferenceSize];
    double lowAmp = 1e9, highAmp = -1e9, lowBright = 1e9, highBright = -1e9;
    int cases = 0;
    int bad = 0;
    std::string first;
    for (const SizeSweep &s : sizes)
        for (size_t j = 0; j < s.amplitude.size(); ++j) {
            ++cases;
            if (ref.amplitude[j] < kMinLineAmplitude) {
                if (bad++ == 0)
                    first = format("1920x1080 L=%u has amplitude %.4f, no lines", kLineCounts[j],
                                   ref.amplitude[j]);
                continue;
            }
            const double amp = s.amplitude[j] / ref.amplitude[j];
            const double bright = s.brightness[j] / ref.brightness[j];
            lowAmp = std::min(lowAmp, amp);
            highAmp = std::max(highAmp, amp);
            lowBright = std::min(lowBright, bright);
            highBright = std::max(highBright, bright);
            if (std::fabs(amp - 1.0) > kAmplitudeTolerance ||
                std::fabs(bright - 1.0) > kBrightnessTolerance) {
                if (bad++ == 0)
                    first = format("%ux%u L=%u amplitude %.4f (%.3f of 1080p), brightness %.4f (%.4f of 1080p)",
                                   s.width, s.height, kLineCounts[j], s.amplitude[j], amp,
                                   s.brightness[j], bright);
            }
        }
    const std::string ratios = format("amplitude ratio %.3f..%.3f (limit 0.850..1.150), brightness ratio %.4f..%.4f (limit 0.970..1.030)",
                                      lowAmp, highAmp, lowBright, highBright);
    if (bad == 0)
        report(true, format("item 2 look: %d cases, %s", cases, ratios.c_str()));
    else
        report(false, format("item 2 look: %d of %d cases out; e.g. %s", bad, cases, first.c_str()));
}

// Aliasing: at L=224 the 720p pictures must show clearly less line amplitude than
// the 4K ones. Without the tap average the two come out about equal.
void checkAliasing(const std::vector<SizeSweep> &sizes) {
    // Indices into kSizes: 960x720 against 2880x2160, and 1280x720 against 3840x2160.
    const std::pair<size_t, size_t> pairs[] = {{0, 6}, {1, 7}};
    double worst = 0.0;
    std::string ratios;
    for (const auto &pair : pairs) {
        const SizeSweep &small = sizes[pair.first];
        const SizeSweep &large = sizes[pair.second];
        const double ratio = small.amplitude[1] / large.amplitude[1];
        worst = std::max(worst, ratio);
        ratios += format(" %ux%u/%ux%u %.3f", small.width, small.height, large.width, large.height, ratio);
    }
    report(worst <= kAliasingLimit,
           format("aliasing: amplitude ratio at L=224 (limit %.2f):%s", kAliasingLimit, ratios.c_str()));
}

// Item 3: no vertical component from 8 to L/2 above the limit, at every grey.
void checkMoire(const std::vector<const GreySweeps *> &groups) {
    double worst = 0.0;
    int cases = 0;
    int over = 0;
    std::string where;
    std::string greys;
    std::string overList;
    for (const GreySweeps *group : groups) {
        greys += (greys.empty() ? "" : ", ") + std::to_string(static_cast<int>(group->grey));
        for (const SizeSweep &s : group->sizes)
            for (size_t j = 0; j < s.moire.size(); ++j) {
                ++cases;
                if (s.moire[j] > worst) {
                    worst = s.moire[j];
                    where = format("%ux%u L=%u grey %d k=%u", s.width, s.height, group->lines[j],
                                   static_cast<int>(group->grey), s.moireBin[j]);
                }
                if (s.moire[j] > moireLimit(group->lines[j]))
                    ++over;
                if (s.moire[j] > moireLimit(group->lines[j]))
                    overList += format("\n      %ux%u L=%u grey %d: %.3f%% at k=%u", s.width, s.height,
                                       group->lines[j], static_cast<int>(group->grey), s.moire[j] * 100.0,
                                       s.moireBin[j]);
            }
    }
    const std::string line = format("item 3 moire: largest Hann-tapered component 8..L/2 is %.3f%% of the mean at %s (limit 0.5%% at 224 lines, 1.5%% at others), %d cases, greys %s",
                                    worst * 100.0, where.c_str(), cases, greys.c_str());
    if (over == 0)
        report(true, line);
    else
        report(false, line + format("\n      %d cases over the limit:%s", over, overList.c_str()));
}

// Density: at 384 and 480 lines the scanlines of 1280x720 add no vertical component
// from 8 to H/2 above the limit, so the pattern stays flat.
void checkDensity(Harness &harness, const FilterCase &filter, std::string &error) {
    constexpr Size size{1280, 720};
    const Rgba input = solid(size_t(size.width) * size.height, 128, 128, 128);
    for (const uint32_t lines : {384u, 480u}) {
        Rgba plainImage;
        Rgba filteredImage;
        if (!harness.render(input, size.width, size.height, optionsFor(filter, lines, 0, 0), 0.0,
                            plainImage, error) ||
            !harness.render(input, size.width, size.height, optionsFor(filter, lines, 100, 0), 0.0,
                            filteredImage, error)) {
            report(false, "density render failed: " + error);
            return;
        }
        const std::vector<double> amp =
            amplitudes(pattern(linearRows(filteredImage, size.width, size.height),
                               linearRows(plainImage, size.width, size.height)));
        double worst = 0.0;
        uint32_t at = 8;
        for (uint32_t k = 8; k <= size.height / 2; ++k)
            if (amp[k] > worst) {
                worst = amp[k];
                at = k;
            }
        report(worst <= kDensityLimit,
               format("density 1280x720 L=%u: largest component 8..H/2 is %.4f at k=%u (limit %.3f)",
                      lines, worst, at, kDensityLimit));
    }
}

// Item 4: Mattias against the CPU port of the original, on 4096 pixels. Each size has
// the line count that keeps 4.19 px per line, so the reference's amplitude holds.
void checkMattias(Harness &harness, const FilterCase &filter, std::string &error) {
    struct MattiasCase {
        Size size;
        uint32_t lines;
    };
    const MattiasCase cases[] = {
        {{1280, 720}, 172}, {{1440, 1080}, 258}, {{1920, 1080}, 258}, {{3840, 2160}, 516}};
    for (const MattiasCase &mattias : cases) {
        const Size size = mattias.size;
        const uint32_t lines = mattias.lines;
        const Rgba input = testPicture(size.width, size.height);
        Rgba out;
        if (!harness.render(input, size.width, size.height, optionsFor(filter, lines, 100, 50), 0.0,
                            out, error)) {
            report(false, "item 4 mattias: render failed: " + error);
            return;
        }
        const crt_reference::Picture picture{size.width, size.height, input.data()};
        crt_reference::MattiasOptions reference;
        reference.lines = lines;
        reference.curvature = 0.5; // CURVATURE 50%
        reference.seconds = 0.0;
        reference.blurScale = size.height / 1080.0;
        // One pixel of mask at 1080p and two at 4K, as the GPU filter.
        reference.maskCell = std::max<uint32_t>(1u, static_cast<uint32_t>(std::floor(size.height / 1080.0 + 0.5)));
        std::vector<int> errors;
        errors.reserve(64 * 64 * 3);
        double sum = 0.0;
        for (uint32_t j = 0; j < 64; ++j)
            for (uint32_t i = 0; i < 64; ++i) {
                // The 4 px offset keeps even and odd columns, on every size.
                const uint32_t x = i * size.width / 64 + size.width / 128 + (i + j) % 4;
                const uint32_t y = j * size.height / 64 + size.height / 128;
                double rgb[3];
                crt_reference::mattiasPixel(picture, x, y, reference, rgb);
                for (int c = 0; c < 3; ++c) {
                    const int want = static_cast<int>(std::lround(rgb[c] * 255.0));
                    const int got = out[(size_t(y) * size.width + x) * 4u + c];
                    const int diff = std::abs(got - want);
                    errors.push_back(diff);
                    sum += diff;
                }
            }
        std::sort(errors.begin(), errors.end());
        const double mean = sum / double(errors.size());
        const int p99 = errors[static_cast<size_t>(std::ceil(0.99 * double(errors.size()))) - 1];
        report(mean <= kMeanErrorLimit && p99 <= kP99ErrorLimit,
               format("item 4 mattias %ux%u L=%u: mean error %.2f of 255 (limit %.0f), p99 %d of 255 (limit %.0f)",
                      size.width, size.height, lines, mean, kMeanErrorLimit, p99, kP99ErrorLimit));
    }
}

// Mean of the 4 pixels from (x, y) on, in channel c.
double runMean(const Rgba &image, uint32_t width, uint32_t x, uint32_t y, int c) {
    double sum = 0.0;
    for (uint32_t i = 0; i < 4; ++i)
        sum += image[(size_t(y) * width + x + i) * 4u + c];
    return sum / 4.0;
}

// Mean of the three channels over a 6x6 block centred on (cx, cy).
double blockMean(const Rgba &image, uint32_t width, uint32_t cx, uint32_t cy) {
    double sum = 0.0;
    for (uint32_t y = cy - 3; y < cy + 3; ++y)
        for (uint32_t x = cx - 3; x < cx + 3; ++x)
            for (int c = 0; c < 3; ++c)
                sum += image[(size_t(y) * width + x) * 4u + c];
    return sum / (6.0 * 6.0 * 3.0);
}

// Black, with an 8 px white bar through the centre: a column, or a row.
Rgba ghostBar(uint32_t width, uint32_t height, bool vertical) {
    Rgba out = solid(size_t(width) * height, 0, 0, 0);
    for (uint32_t y = 0; y < height; ++y)
        for (uint32_t x = 0; x < width; ++x) {
            const bool on = vertical ? (x >= width / 2 - 4 && x < width / 2 + 4)
                                     : (y >= height / 2 - 4 && y < height / 2 + 4);
            if (on) {
                uint8_t *p = out.data() + (size_t(y) * width + x) * 4u;
                p[0] = p[1] = p[2] = 255;
            }
        }
    return out;
}

// Ghosts: Mattias draws each colour shifted to one side of a bar: R 16 px left, G 32 px
// and B 33 px right, R 21 px and G 18 px down. The mirror side stays dark.
void checkGhosts(Harness &harness, const FilterCase &filter, std::string &error) {
    constexpr Size size{1920, 1080};
    const Rgba vertical = ghostBar(size.width, size.height, true);
    const Rgba horizontal = ghostBar(size.width, size.height, false);
    Rgba verticalOut;
    Rgba horizontalOut;
    if (!harness.render(vertical, size.width, size.height, optionsFor(filter, kDefaultLines, 0, 0), 0.0,
                        verticalOut, error) ||
        !harness.render(horizontal, size.width, size.height, optionsFor(filter, kDefaultLines, 0, 0), 0.0,
                        horizontalOut, error)) {
        report(false, "ghosts render failed: " + error);
        return;
    }
    struct Ghost {
        const char *name;
        bool vertical;
        int channel;
        int offset;
    };
    const Ghost ghosts[] = {{"R 16 px left", true, 0, -16},
                            {"G 32 px right", true, 1, 32},
                            {"B 33 px right", true, 2, 33},
                            {"R 21 px down", false, 0, 21},
                            {"G 18 px down", false, 1, 18}};
    const uint32_t cx = size.width / 2;
    const uint32_t cy = size.height / 2;
    for (const Ghost &ghost : ghosts) {
        const Rgba &image = ghost.vertical ? verticalOut : horizontalOut;
        // The vertical bar is read along row H/2, the horizontal one along columns W/2-2..W/2+1.
        const auto probe = [&](int offset) {
            return ghost.vertical
                       ? runMean(image, size.width, uint32_t(int(cx) + offset), cy, ghost.channel)
                       : runMean(image, size.width, cx - 2, uint32_t(int(cy) + offset), ghost.channel);
        };
        const double ghostSide = probe(ghost.offset);
        const double mirror = probe(-ghost.offset);
        report(ghostSide >= 10.0 && mirror <= 4.0,
               format("ghost %s: %.1f on the ghost side, %.1f on the mirror (limits 10 and 4)",
                      ghost.name, ghostSide, mirror));
    }
}

// Item 5: with animation off, time does not change the bytes. With it on, the
// output depends on the time alone, and it wraps at the period.
void checkTime(Harness &harness, const FilterCase &filter, std::string &error) {
    const Size size = kSizes[kReferenceSize];
    const Rgba input = solid(size_t(size.width) * size.height, 128, 128, 128);
    const auto draw = [&](const SdlGpuCrtOptions &options, double seconds, Rgba &out) {
        return harness.render(input, size.width, size.height, options, seconds, out, error);
    };
    // Still: with animation off there is no grain, so the centre 64x64 block is flat
    // to 2 levels, 1 px apart and 12 px apart.
    Rgba still;
    if (!draw(optionsFor(filter, kDefaultLines, 0, 0), 0.0, still)) {
        report(false, "item 5 still: render failed: " + error);
        return;
    }
    constexpr int kGrainLimit = 2;
    int stepX = 0;
    int stepY = 0;
    for (uint32_t y = size.height / 2 - 32; y < size.height / 2 + 32; ++y)
        for (uint32_t x = size.width / 2 - 32; x < size.width / 2 + 32; ++x)
            for (size_t c = 0; c < 3; ++c) {
                const int p = still[(size_t(y) * size.width + x) * 4u + c];
                stepX = std::max(stepX, std::abs(p - still[(size_t(y) * size.width + x + 12) * 4u + c]));
                stepY = std::max(stepY, std::abs(p - still[(size_t(y + 1) * size.width + x) * 4u + c]));
            }
    report(stepX <= kGrainLimit && stepY <= kGrainLimit,
           format("item 5 still: centre 64x64 steps at most %d at 12 px and %d at 1 px (limit %d)",
                  stepX, stepY, kGrainLimit));

    SdlGpuCrtOptions options = optionsFor(filter, kDefaultLines, 100, 0);
    if (!filter.animated) {
        skip("item 5 animation", "this filter has no time effect in the plan");
        return;
    }
    options.animation = true;
    Rgba at10, at105, again, wrapped;
    if (!draw(options, 10.0, at10) || !draw(options, 10.5, at105) || !draw(options, 10.0, again) ||
        !draw(options, 10.0 + kAnimationPeriod, wrapped)) {
        report(false, "item 5 animation: render failed: " + error);
        return;
    }
    report(at10 == again,
           format("item 5 animation: time 10 after another frame differs in %zu bytes (limit 0)",
                  countDifferent(at10, again)));
    report(at10 == wrapped,
           format("item 5 animation: time 10 and 10 + period differ in %zu bytes (limit 0)",
                  countDifferent(at10, wrapped)));
    report(at10 != at105,
           format("item 5 animation: time 10 and 10.5 differ in %zu bytes (must be above 0)",
                  countDifferent(at10, at105)));
}

// Item 6: a 2 px bar stays at most 4 px wide across the column profile.
void checkSharpness(Harness &harness, const FilterCase &filter, std::string &error) {
    uint32_t widest = 0;
    double weakest = 1e9;
    int bad = 0;
    std::string first;
    for (const Size size : kSizes) {
        const Rgba input = barPicture(size.width, size.height);
        Rgba out;
        if (!harness.render(input, size.width, size.height, optionsFor(filter, kDefaultLines, 100, 0),
                            0.0, out, error)) {
            report(false, "item 6 sharpness: render failed: " + error);
            return;
        }
        const std::vector<double> levels = columnLevels(out, size.width, size.height);
        const double peak = *std::max_element(levels.begin(), levels.end());
        const double low = *std::min_element(levels.begin(), levels.end());
        const double threshold = (peak + low) / 2.0;
        uint32_t width = 0;
        for (double level : levels)
            if (level > threshold)
                ++width;
        widest = std::max(widest, width);
        weakest = std::min(weakest, peak - low);
        if ((width == 0 || width > kBarWidthLimit || peak - low < 100.0) && bad++ == 0)
            first = format("%ux%u bar %u px wide, contrast %.0f of 255", size.width, size.height, width,
                           peak - low);
    }
    if (bad == 0)
        report(true, format("item 6 sharpness: bar at most %u px wide over 8 sizes (limit %u), weakest contrast %.0f of 255",
                            widest, kBarWidthLimit, weakest));
    else
        report(false, format("item 6 sharpness: %d sizes out; e.g. %s (limit %u px)", bad, first.c_str(),
                             kBarWidthLimit));
}

// Mask cell: on a flat grey row the colour changes only at the cell edges, one pixel
// per cell at 1080p and two at 4K. Inside a cell the step is at most 1.
void checkMaskCell(Harness &harness, const FilterCase &filter, std::string &error) {
    struct MaskCase {
        Size size;
        uint32_t cell;
    };
    const MaskCase cases[] = {{{1920, 1080}, 1u}, {{3840, 2160}, 2u}};
    for (const MaskCase &mask : cases) {
        const Size size = mask.size;
        const Rgba input = solid(size_t(size.width) * size.height, 128, 128, 128);
        Rgba out;
        if (!harness.render(input, size.width, size.height, optionsFor(filter, kDefaultLines, 0, 0), 0.0,
                            out, error)) {
            report(false, "mask cell render failed: " + error);
            return;
        }
        const size_t row = size_t(size.height / 2) * size.width;
        int insideMax = 0;
        int edgeMin = 255;
        int bad = 0;
        for (uint32_t x = size.width / 2 - 48; x < size.width / 2 + 48; ++x) {
            int step = 0;
            for (size_t c = 0; c < 3; ++c)
                step = std::max(step, std::abs(int(out[(row + x + 1) * 4u + c]) - int(out[(row + x) * 4u + c])));
            if ((x + 1) % mask.cell == 0) {
                edgeMin = std::min(edgeMin, step);
                bad += step < 2;
            } else {
                insideMax = std::max(insideMax, step);
                bad += step > 1;
            }
        }
        report(bad == 0,
               format("mask cell %ux%u (cell %u px): inside a cell at most %d, at an edge at least %d (limits 1 and 2)",
                      size.width, size.height, mask.cell, insideMax, edgeMin));
    }
}

// Curvature: a flat grey 192 picture, read in 6x6 blocks at the corners and the centre.
// At curvature 100 the corners fall outside the tube; at 0 they are bright.
void checkCurvature(Harness &harness, const FilterCase &filter, std::string &error) {
    const Size size = kSizes[kReferenceSize];
    const Rgba input = solid(size_t(size.width) * size.height, 192, 192, 192);
    Rgba curved;
    Rgba flat;
    if (!harness.render(input, size.width, size.height, optionsFor(filter, kDefaultLines, 100, 100), 0.0,
                        curved, error) ||
        !harness.render(input, size.width, size.height, optionsFor(filter, kDefaultLines, 100, 0), 0.0,
                        flat, error)) {
        report(false, "curvature render failed: " + error);
        return;
    }
    // Corners 3/200 of the size in from each edge.
    const uint32_t left = 3 * size.width / 200;
    const uint32_t right = size.width - 1 - left;
    const uint32_t top = 3 * size.height / 200;
    const uint32_t bottom = size.height - 1 - top;
    double cornerMax = 0.0;
    double cornerMin = 255.0;
    for (const uint32_t x : {left, right})
        for (const uint32_t y : {top, bottom}) {
            cornerMax = std::max(cornerMax, blockMean(curved, size.width, x, y));
            cornerMin = std::min(cornerMin, blockMean(flat, size.width, x, y));
        }
    const double centre = blockMean(curved, size.width, size.width / 2, size.height / 2);
    report(cornerMax <= 2.0 && centre >= 100.0,
           format("curvature 100: corners at most %.1f, centre at least %.1f (limits 2 and 100)",
                  cornerMax, centre));
    report(cornerMin >= 60.0, format("curvature 0: corners at least %.1f (limit 60)", cornerMin));
}

// Item 7a: the uniform block for a few configurations, against hand values.
void checkUniforms() {
    struct Case {
        const char *name;
        Size frame;
        int lines;
        int scanlines;
        int brightness;
        int curvature;
        bool animation;
        double seconds;
        std::array<double, 4> size;
        std::array<double, 4> tube;
        std::array<double, 4> look;
        std::array<double, 4> extra;
    };
    const Case cases[] = {
        {"1920x1080 defaults", {1920, 1080}, 224, 100, 100, 50, false, 5.0,
         {1920.0, 1080.0, 1.0 / 1920.0, 1.0 / 1080.0}, {224.0, 224.0 * 1920.0 / 1080.0, 1.0, 1.0},
         {1.0, 1.0, 1.0, 0.0}, {0.0, 0.0, 0.0, 0.0}},
        {"3840x2160 animated", {3840, 2160}, 240, 50, 150, 0, true, 700.0,
         {3840.0, 2160.0, 1.0 / 3840.0, 1.0 / 2160.0}, {240.0, 240.0 * 3840.0 / 2160.0, 2.0, 2.0},
         {0.5, 1.5, 0.0, 700.0 - kAnimationPeriod}, {1.0, 0.0, 0.0, 0.0}},
        {"2880x2160 144 lines", {2880, 2160}, 144, 100, 100, 50, false, 0.0,
         {2880.0, 2160.0, 1.0 / 2880.0, 1.0 / 2160.0}, {144.0, 144.0 * 2880.0 / 2160.0, 2.0, 2.0},
         {1.0, 1.0, 1.0, 0.0}, {0.0, 0.0, 0.0, 0.0}},
        {"960x720 160 lines", {960, 720}, 160, 100, 100, 50, false, 0.0,
         {960.0, 720.0, 1.0 / 960.0, 1.0 / 720.0}, {160.0, 160.0 * 960.0 / 720.0, 720.0 / 1080.0, 1.0},
         {1.0, 1.0, 1.0, 0.0}, {0.0, 0.0, 0.0, 0.0}},
        {"2560x1440 flat", {2560, 1440}, 224, 100, 100, 0, false, 0.0,
         {2560.0, 1440.0, 1.0 / 2560.0, 1.0 / 1440.0}, {224.0, 224.0 * 2560.0 / 1440.0, 1440.0 / 1080.0, 1.0},
         {1.0, 1.0, 0.0, 0.0}, {0.0, 0.0, 0.0, 0.0}},
        {"1440x1080 240 lines", {1440, 1080}, 240, 100, 100, 50, false, 0.0,
         {1440.0, 1080.0, 1.0 / 1440.0, 1.0 / 1080.0}, {240.0, 240.0 * 1440.0 / 1080.0, 1.0, 1.0},
         {1.0, 1.0, 1.0, 0.0}, {0.0, 0.0, 0.0, 0.0}},
    };
    static const char *blockNames[4] = {"size", "tube", "look", "extra"};
    int bad = 0;
    std::string first;
    for (const Case &c : cases) {
        SdlGpuCrtOptions options;
        options.filter = SdlGpuCrtFilter::Scanlines;
        options.lines = c.lines;
        options.scanlines = c.scanlines;
        options.brightness = c.brightness;
        options.curvature = c.curvature;
        options.animation = c.animation;
        const GsCrtUniforms u = SdlGpuCrt::uniforms(options, c.frame.width, c.frame.height, c.seconds);
        const float *blocks[4] = {u.size, u.tube, u.look, u.extra};
        const std::array<double, 4> *wants[4] = {&c.size, &c.tube, &c.look, &c.extra};
        for (int b = 0; b < 4; ++b)
            for (int i = 0; i < 4; ++i) {
                const double got = blocks[b][i];
                const double want = (*wants[b])[i];
                if (std::fabs(got - want) > 1e-5 * std::max(1.0, std::fabs(want)) && bad++ == 0)
                    first = format("%s %s[%d] = %.6f, expected %.6f", c.name, blockNames[b], i, got, want);
            }
    }
    if (bad == 0)
        report(true, format("item 7 uniforms: %zu configurations match", std::size(cases)));
    else
        report(false, format("item 7 uniforms: %d values off; e.g. %s", bad, first.c_str()));
}

// Item 7b: a forced failure returns false and leaves the destination alone. The
// failure latches until release(), after which the next render works. Not checked
// here: that the pipelines are not rebuilt on each failed frame. That path returns
// before any pipeline is touched.
void checkFailure(SdlGpuDevice &device, Harness &harness, const FilterCase &filter, std::string &error) {
    const Size size = kSizes[kReferenceSize];
    SDL_GPUDevice *gpu = device.handle();
    Textures textures;
    textures.device = gpu;
    textures.picture = createTexture(gpu, size.width, size.height, SDL_GPU_TEXTUREUSAGE_SAMPLER);
    textures.destination = createTexture(
        gpu, size.width, size.height, SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER);
    if (!textures.picture || !textures.destination) {
        report(false, std::string("item 7 failure: SDL_CreateGPUTexture: ") + SDL_GetError());
        return;
    }
    const SDL_FColor clear{17.0f / 255.0f, 34.0f / 255.0f, 51.0f / 255.0f, 1.0f};
    const Rgba input = solid(size_t(size.width) * size.height, 128, 128, 128);
    if (!fill(device, textures.destination, clear, error) ||
        !upload(device, textures.picture, input, size.width, size.height, error)) {
        report(false, "item 7 failure: setup failed: " + error);
        return;
    }

    SdlGpuCrt &crt = harness.crt();
    crt.setFailureForTests(true);
    SDL_GPUCommandBuffer *commands = SDL_AcquireGPUCommandBuffer(gpu);
    if (!commands) {
        crt.setFailureForTests(false);
        report(false, std::string("item 7 failure: SDL_AcquireGPUCommandBuffer: ") + SDL_GetError());
        return;
    }
    std::string message;
    const bool rendered = crt.render(commands, textures.picture, textures.destination, size.width,
                                     size.height, optionsFor(filter, kDefaultLines, 100, 50), 0.0, message);
    // Submitted, not cancelled: whatever the failed call recorded still runs.
    const bool submitted = SDL_SubmitGPUCommandBuffer(commands);
    if (!submitted)
        report(false, std::string("item 7 failure: SDL_SubmitGPUCommandBuffer: ") + SDL_GetError());
    crt.setFailureForTests(false);

    Rgba after;
    if (!device.downloadTexture(textures.destination, size.width, size.height, after, error)) {
        report(false, "item 7 failure: downloadTexture: " + error);
        return;
    }
    const size_t changed = countDifferent(after, solid(size_t(size.width) * size.height, 17, 34, 51));
    report(submitted && !rendered && !message.empty() && changed == 0,
           format("item 7 forced failure: render returned %s (\"%s\"), destination changed in %zu bytes (limit 0)",
                  rendered ? "true" : "false", message.c_str(), changed));

    // The failure holds until release(): with the hook off, the next render still fails.
    error.clear();
    Rgba latched;
    const bool renderedAgain = harness.render(input, size.width, size.height,
                                              optionsFor(filter, kDefaultLines, 100, 50), 0.0, latched, error);
    report(!renderedAgain && !error.empty(), "item 7 latch: render fails until release(): \"" + error + "\"");
    crt.release(); // a failure latches until this

    Rgba again;
    const bool recovered = harness.render(input, size.width, size.height,
                                          optionsFor(filter, kDefaultLines, 100, 50), 0.0, again, error);
    report(recovered, recovered ? "item 7 recovery: render works again after the failure"
                                : "item 7 recovery: render failed after the failure: " + error);
}

bool run(SdlGpuDevice &device, const FilterCase &filter) {
    std::printf("dq8-crt-tests %s on %s\n", filter.name, device.driverName().c_str());
    Harness harness(device);
    std::string error;
    const std::vector<uint32_t> allLines(std::begin(kLineCounts), std::end(kLineCounts));

    // Items 1 to 3: every size and line count, at grey 128 (items 1 and 2) and,
    // for the filters that list it, 192 (item 3).
    GreySweeps mid, bright;
    if (!sweepAllSizes(harness, filter, 128, allLines, mid, error) ||
        (filter.grey192 && !sweepAllSizes(harness, filter, 192, allLines, bright, error))) {
        std::fprintf(stderr, "FAIL render: %s\n", error.c_str());
        return false;
    }
    checkCount(mid.sizes);
    checkLook(mid.sizes);
    checkAliasing(mid.sizes);
    std::vector<const GreySweeps *> moireGroups = {&mid};
    if (filter.grey192)
        moireGroups.push_back(&bright);
    checkMoire(moireGroups);
    checkDensity(harness, filter, error);

    if (filter.mattias) {
        checkMattias(harness, filter, error);
        checkGhosts(harness, filter, error);
    } else {
        skip("item 4 fidelity", "Mattias only");
        skip("ghosts", "Mattias only");
    }

    checkTime(harness, filter, error);

    if (filter.mask)
        checkMaskCell(harness, filter, error);
    else
        skip("mask cell", "Scanlines has no mask");
    checkCurvature(harness, filter, error);

    if (filter.sharpness)
        checkSharpness(harness, filter, error);
    else
        skip("item 6 sharpness", "Scanlines and Hyllian only");

    checkUniforms();
    checkFailure(device, harness, filter, error);
    return g_failures == 0;
}

} // namespace

int main(int argc, char **argv) {
    const FilterCase *filter = argc == 2 ? findFilter(argv[1]) : nullptr;
    if (!filter) {
        std::fprintf(stderr, "usage: dq8-crt-tests <scanlines|mattias|hyllian|newpixie|consumer>\n");
        return 2;
    }
    if (!SDL_Init(SDL_INIT_VIDEO))
        return 77;
    int result;
    {
        SdlGpuDevice device;
        std::string error;
        if (!device.create(error)) {
            std::fprintf(stderr, "SKIP: %s\n", error.c_str());
            SDL_Quit();
            return 77;
        }
        result = run(device, *filter) ? 0 : 1;
    }
    SDL_Quit();
    return result;
}
