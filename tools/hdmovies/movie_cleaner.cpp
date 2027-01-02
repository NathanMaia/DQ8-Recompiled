// dq8-movie-cleaner: temporal cleanup of DQ8 movie frames, run before upscaling.
//
//   dq8-movie-cleaner <input.rgb> <output.rgb> <frames>
//
// The input and output are raw rgb24 frames of 512x448, one after another. The
// input must hold exactly <frames> frames. Each frame is matched against its two
// neighbours on each side (block motion search with quarter-pixel refinement),
// and each pixel is blended with the motion-compensated pixels of those frames.
// Frames are independent, so they are processed in parallel.
//
// Exit codes: 0 done; 1 bad arguments; 2 input missing, unreadable or of the
// wrong size; 3 output not written (a partial file is removed); 4 other error,
// such as running out of memory.
//
// The arithmetic must stay byte-identical to the filter it was ported from.
// Change it only together with a new comparison against that filter's output.

#include <immintrin.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <new>
#include <thread>
#include <vector>

namespace {

constexpr int kWidth = 512;
constexpr int kHeight = 448;
constexpr std::size_t kFrameBytes = static_cast<std::size_t>(kWidth) * kHeight * 3;
constexpr int kBlock = 8;                   // motion block step, in pixels
constexpr int kBlocksX = kWidth / kBlock;   // 64
constexpr int kBlocksY = kHeight / kBlock;  // 56
constexpr int kSearchRange = 28;            // full-search radius, in pixels
constexpr int kPad = 48;                    // luma border, copied from the nearest edge pixel
constexpr int kPaddedWidth = kWidth + 2 * kPad;
constexpr int kPaddedHeight = kHeight + 2 * kPad;
constexpr int kNeighbours = 2;              // frames used on each side of the current one
constexpr float kSigma = 6.0f;              // falloff of the block confidence
constexpr int kMaxFrames = 100000;

// The whole input clip: colour frames as read, and one padded luma plane per frame for the motion search.
struct Clip {
    int frames = 0;
    std::vector<std::uint8_t> rgb;
    std::vector<std::vector<std::uint8_t>> luma;
};

// Block motion from one frame to a neighbour.
struct MotionField {
    std::vector<int> mx;           // horizontal vector per block, in quarter pixels
    std::vector<int> my;           // vertical vector per block, in quarter pixels
    std::vector<float> confidence; // per block, 0 to 1; empty when there is no such neighbour
};

std::size_t frameOffset(int t) {
    return static_cast<std::size_t>(t) * kFrameBytes;
}

// Luma pixel (x, y) of frame t. x and y may point into the border, down to -kPad.
const std::uint8_t *lumaAt(const Clip &clip, int t, int x, int y) {
    return &clip.luma[t][static_cast<std::size_t>(y + kPad) * kPaddedWidth + (x + kPad)];
}

// Sixteen luma pixels, widened to 16-bit lanes.
inline __m256i loadRow16(const std::uint8_t *p) {
    return _mm256_cvtepu8_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i *>(p)));
}

// Sum of absolute differences between two 16x16 luma blocks whose rows are kPaddedWidth apart.
// Stops as soon as the running sum reaches `limit`: the caller only compares it with its best
// candidate, so the result of the search does not change.
inline int blockSad(const std::uint8_t *a, const std::uint8_t *b, int limit) {
    int total = 0;
    for (int row = 0; row < 16; row += 4) {
        __m128i sums = _mm_setzero_si128();
        for (int k = row; k < row + 4; k++) {
            __m128i va = _mm_loadu_si128(reinterpret_cast<const __m128i *>(a + k * kPaddedWidth));
            __m128i vb = _mm_loadu_si128(reinterpret_cast<const __m128i *>(b + k * kPaddedWidth));
            sums = _mm_add_epi64(sums, _mm_sad_epu8(va, vb));
        }
        total += _mm_cvtsi128_si32(sums) + _mm_extract_epi16(sums, 4);
        if (total >= limit) return total;
    }
    return total;
}

// Bilinear luma sample of frame t at a fractional position.
float sampleLuma(const Clip &clip, int t, float x, float y) {
    int x0 = static_cast<int>(std::floor(x));
    int y0 = static_cast<int>(std::floor(y));
    float fx = x - x0;
    float fy = y - y0;
    x0 = std::clamp(x0, -kPad, kWidth + kPad - 2);
    y0 = std::clamp(y0, -kPad, kHeight + kPad - 2);
    const std::uint8_t *p = lumaAt(clip, t, x0, y0);
    return (p[0] * (1 - fx) + p[1] * fx) * (1 - fy) +
           (p[kPaddedWidth] * (1 - fx) + p[kPaddedWidth + 1] * fx) * fy;
}

// Cost of the 16x16 block at (x, y) of frame b, moved by (dxQ, dyQ) quarter pixels, against the
// same block of frame a (`block`): the sum of absolute differences over the 256 pixels.
float subpixelCost(const Clip &clip, const std::uint8_t *block, int b, int x, int y, int dxQ, int dyQ) {
    const int ix = dxQ >> 2;
    const int iy = dyQ >> 2;
    const int fx = dxQ & 3;
    const int fy = dyQ & 3;
    const int x0 = x + ix;
    const int y0 = y + iy;
    if (x0 < -kPad || y0 < -kPad || x0 + 17 > kWidth + kPad || y0 + 17 > kHeight + kPad) {
        // Too close to the border for the vector loads: slow path with bilinear samples.
        float sum = 0;
        for (int n = 0; n < 16; n++)
            for (int m = 0; m < 16; m++)
                sum += std::fabs(block[n * kPaddedWidth + m] -
                                 sampleLuma(clip, b, x + m + dxQ / 4.f, y + n + dyQ / 4.f));
        return sum;
    }

    // Bilinear weights in sixteenths; they always add up to 16.
    const __m256i wTopLeft = _mm256_set1_epi16(static_cast<short>((4 - fx) * (4 - fy)));
    const __m256i wTopRight = _mm256_set1_epi16(static_cast<short>(fx * (4 - fy)));
    const __m256i wBottomLeft = _mm256_set1_epi16(static_cast<short>((4 - fx) * fy));
    const __m256i wBottomRight = _mm256_set1_epi16(static_cast<short>(fx * fy));
    const __m256i ones = _mm256_set1_epi16(1);
    __m256i total = _mm256_setzero_si256();

    const std::uint8_t *row = lumaAt(clip, b, x0, y0);
    for (int n = 0; n < 16; n++, row += kPaddedWidth) {
        __m256i interpolated = _mm256_add_epi16(
            _mm256_add_epi16(_mm256_mullo_epi16(loadRow16(row), wTopLeft),
                             _mm256_mullo_epi16(loadRow16(row + 1), wTopRight)),
            _mm256_add_epi16(_mm256_mullo_epi16(loadRow16(row + kPaddedWidth), wBottomLeft),
                             _mm256_mullo_epi16(loadRow16(row + kPaddedWidth + 1), wBottomRight)));
        // Both sides are sixteen times the pixel values, so the difference is exact in 16-bit lanes.
        __m256i difference = _mm256_sub_epi16(interpolated,
                                              _mm256_slli_epi16(loadRow16(block + n * kPaddedWidth), 4));
        total = _mm256_add_epi32(total, _mm256_madd_epi16(_mm256_abs_epi16(difference), ones));
    }

    alignas(32) int partial[8];
    _mm256_store_si256(reinterpret_cast<__m256i *>(partial), total);
    int sum = 0;
    for (int k : partial) sum += k;
    return sum / 16.f;
}

// Motion from frame a to frame b: one vector and one confidence per 8x8 block of frame a.
// Each block is matched as a 16x16 window centred on its cell.
MotionField estimateMotion(const Clip &clip, int a, int b) {
    MotionField field;
    field.mx.assign(kBlocksX * kBlocksY, 0);
    field.my.assign(kBlocksX * kBlocksY, 0);
    field.confidence.assign(kBlocksX * kBlocksY, 0.f);

    for (int j = 0; j < kBlocksY; j++) {
        for (int i = 0; i < kBlocksX; i++) {
            const int index = j * kBlocksX + i;
            const int x = i * kBlock - 4;
            const int y = j * kBlock - 4;
            const std::uint8_t *block = lumaAt(clip, a, x, y);
            int best = 1 << 30;
            int bestX = 0;
            int bestY = 0;

            // Keeps the candidate if it beats the best so far. The penalty favours short vectors.
            auto tryVector = [&](int dx, int dy) {
                if (x + dx < -kPad || y + dy < -kPad || x + dx + 16 > kWidth + kPad ||
                    y + dy + 16 > kHeight + kPad)
                    return;
                const int penalty = 2 * (std::abs(dx) + std::abs(dy));
                const int cost = blockSad(block, lumaAt(clip, b, x + dx, y + dy), best - penalty) + penalty;
                if (cost < best) {
                    best = cost;
                    bestX = dx;
                    bestY = dy;
                }
            };

            // Candidates: no motion, the left and upper neighbours' vectors, then a full search if those match badly.
            tryVector(0, 0);
            if (i > 0) tryVector(field.mx[index - 1] / 4, field.my[index - 1] / 4);
            if (j > 0) tryVector(field.mx[index - kBlocksX] / 4, field.my[index - kBlocksX] / 4);
            if (best > 256) {
                for (int dy = -kSearchRange; dy <= kSearchRange; dy++)
                    for (int dx = -kSearchRange; dx <= kSearchRange; dx++) tryVector(dx, dy);
            }

            // Quarter-pixel refinement around the best whole-pixel vector: steps of 2, then 1.
            float bestCost = 1e9f;
            int qx = bestX * 4;
            int qy = bestY * 4;
            for (int step : {2, 1}) {
                const int centreX = qx;
                const int centreY = qy;
                for (int v = -1; v <= 1; v++) {
                    for (int u = -1; u <= 1; u++) {
                        const int candidateX = centreX + u * step;
                        const int candidateY = centreY + v * step;
                        const float cost = subpixelCost(clip, block, b, x, y, candidateX, candidateY);
                        if (cost < bestCost) {
                            bestCost = cost;
                            qx = candidateX;
                            qy = candidateY;
                        }
                    }
                }
            }

            field.mx[index] = qx;
            field.my[index] = qy;
            const float meanError = bestCost / 256;
            field.confidence[index] = std::exp(-(meanError / kSigma) * (meanError / kSigma));
        }
    }
    return field;
}

// Colour predicted at pixel (x, y) from a neighbouring colour frame moved by the motion field.
// Blends the four blocks that overlap the pixel. Writes the colour to out[0..2] and returns the total weight.
float predictColour(const MotionField &field, const std::uint8_t *frame, int x, int y, float *out) {
    const float bx = (x + .5f) / kBlock - .5f;
    const float by = (y + .5f) / kBlock - .5f;
    const int i = static_cast<int>(std::floor(bx));
    const int j = static_cast<int>(std::floor(by));
    const float fx = bx - i;
    const float fy = by - j;
    float totalWeight = 0;
    out[0] = 0;
    out[1] = 0;
    out[2] = 0;

    for (int v = 0; v < 2; v++) {
        for (int u = 0; u < 2; u++) {
            const int ii = std::clamp(i + u, 0, kBlocksX - 1);
            const int jj = std::clamp(j + v, 0, kBlocksY - 1);
            const float g = (u ? fx : 1 - fx) * (v ? fy : 1 - fy);
            const int k = jj * kBlocksX + ii;
            const float w = g * field.confidence[k];
            if (w < 1e-4f) continue;

            const int sx = std::clamp(x + field.mx[k] / 4, 0, kWidth - 1);
            const int sy = std::clamp(y + field.my[k] / 4, 0, kHeight - 1);
            const std::uint8_t *p = frame + (static_cast<std::size_t>(sy) * kWidth + sx) * 3;
            for (int c = 0; c < 3; c++) out[c] += w * p[c];
            totalWeight += w;
        }
    }
    if (totalWeight > 1e-4f) {
        for (int c = 0; c < 3; c++) out[c] /= totalWeight;
    }
    return totalWeight;
}

// Cleans frame t into outFrame: each pixel is blended with the motion-compensated pixels of the
// neighbouring frames, where those match it.
void cleanFrame(const Clip &clip, int t, std::uint8_t *outFrame) {
    MotionField fields[2 * kNeighbours + 1];
    for (int k = -kNeighbours; k <= kNeighbours; k++) {
        if (k != 0 && t + k >= 0 && t + k < clip.frames) fields[k + kNeighbours] = estimateMotion(clip, t, t + k);
    }

    const std::uint8_t *current = clip.rgb.data() + frameOffset(t);
    for (int y = 0; y < kHeight; y++) {
        for (int x = 0; x < kWidth; x++) {
            const std::uint8_t *pixel = current + (static_cast<std::size_t>(y) * kWidth + x) * 3;
            float sum[3] = {static_cast<float>(pixel[0]), static_cast<float>(pixel[1]),
                            static_cast<float>(pixel[2])};
            float weightSum = 1;

            for (int k = -kNeighbours; k <= kNeighbours; k++) {
                const MotionField &field = fields[k + kNeighbours];
                if (field.confidence.empty()) continue;

                float predicted[3];
                const float w0 = predictColour(field, clip.rgb.data() + frameOffset(t + k), x, y, predicted);
                if (w0 < .01f) continue;

                // Neighbours that differ a lot from this pixel count for less.
                const float difference = (std::fabs(predicted[0] - pixel[0]) +
                                          2 * std::fabs(predicted[1] - pixel[1]) +
                                          std::fabs(predicted[2] - pixel[2])) / 4;
                float w = w0 * (1 / (1 + (difference / 32) * (difference / 32) * (difference / 32) *
                                               (difference / 32)));
                if (std::abs(k) == kNeighbours) w *= .7f;  // the farthest frames count for less

                for (int c = 0; c < 3; c++) sum[c] += w * predicted[c];
                weightSum += w;
            }

            std::uint8_t *out = outFrame + (static_cast<std::size_t>(y) * kWidth + x) * 3;
            for (int c = 0; c < 3; c++) {
                out[c] = static_cast<std::uint8_t>(std::clamp(sum[c] / weightSum + .5f, 0.f, 255.f));
            }
        }
    }
}

// Calls fn(i) for every i in [0, count), spread over `threads` threads. An exception thrown by a
// worker stops the others and is rethrown here.
template <class Fn>
void parallelFor(int count, unsigned threads, Fn fn) {
    std::atomic<int> next{0};
    std::vector<std::exception_ptr> errors(threads);
    std::vector<std::thread> pool;
    for (unsigned i = 0; i < threads; i++) {
        pool.emplace_back([&, i] {
            try {
                for (int index = next++; index < count; index = next++) fn(index);
            } catch (...) {
                errors[i] = std::current_exception();
                next = count;
            }
        });
    }
    for (std::thread &worker : pool) worker.join();
    for (const std::exception_ptr &error : errors) {
        if (error) std::rethrow_exception(error);
    }
}

// Fills the padded luma planes. The weights 77, 150 and 29 over 256 are the integer luma of the filter.
void buildLuma(Clip &clip) {
    clip.luma.assign(clip.frames, std::vector<std::uint8_t>(static_cast<std::size_t>(kPaddedWidth) * kPaddedHeight));
    for (int t = 0; t < clip.frames; t++) {
        const std::uint8_t *rgb = clip.rgb.data() + frameOffset(t);
        std::vector<std::uint8_t> &plane = clip.luma[t];
        for (int y = 0; y < kPaddedHeight; y++) {
            const int sourceY = std::clamp(y - kPad, 0, kHeight - 1);
            for (int x = 0; x < kPaddedWidth; x++) {
                const int sourceX = std::clamp(x - kPad, 0, kWidth - 1);
                const std::uint8_t *p = rgb + (static_cast<std::size_t>(sourceY) * kWidth + sourceX) * 3;
                plane[static_cast<std::size_t>(y) * kPaddedWidth + x] =
                    static_cast<std::uint8_t>((p[0] * 77 + p[1] * 150 + p[2] * 29) >> 8);
            }
        }
    }
}

// Cleans the whole clip. Returns the output frames, the same size as the input.
std::vector<std::uint8_t> cleanClip(const Clip &clip) {
    std::vector<std::uint8_t> out(clip.rgb.size());
    const unsigned threads = std::max(1u, std::thread::hardware_concurrency());
    parallelFor(clip.frames, threads, [&](int t) { cleanFrame(clip, t, out.data() + frameOffset(t)); });
    return out;
}

// Reads exactly `frames` rgb24 frames. A file of any other size is rejected before it is read.
bool readClip(const std::filesystem::path &path, int frames, Clip &clip) {
    const std::uintmax_t expected = static_cast<std::uintmax_t>(frames) * kFrameBytes;
    std::error_code error;
    const std::uintmax_t actual = std::filesystem::file_size(path, error);
    if (error) {
        std::wcerr << L"dq8-movie-cleaner: cannot read input " << path.wstring() << L"\n";
        return false;
    }
    if (actual != expected) {
        std::wcerr << L"dq8-movie-cleaner: input " << path.wstring() << L" has " << actual
                   << L" bytes, expected " << expected << L" for " << frames << L" frames\n";
        return false;
    }

    std::ifstream in(path, std::ios::binary);
    clip.rgb.resize(static_cast<std::size_t>(expected));
    in.read(reinterpret_cast<char *>(clip.rgb.data()), static_cast<std::streamsize>(expected));
    if (!in || in.gcount() != static_cast<std::streamsize>(expected)) {
        std::wcerr << L"dq8-movie-cleaner: cannot read input " << path.wstring() << L"\n";
        return false;
    }
    clip.frames = frames;
    return true;
}

// Writes the output in one go. If the file was created but the write failed, the partial file is removed.
bool writeClip(const std::filesystem::path &path, const std::vector<std::uint8_t> &data) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out.write(reinterpret_cast<const char *>(data.data()), static_cast<std::streamsize>(data.size()));
    out.close();
    if (!out.fail()) return true;

    std::error_code ignored;
    std::filesystem::remove(path, ignored);
    return false;
}

// Accepts a whole number of frames from 1 to kMaxFrames.
bool parseFrameCount(const wchar_t *text, int &frames) {
    if (text == nullptr || *text == L'\0') return false;
    long long value = 0;
    for (const wchar_t *p = text; *p != L'\0'; ++p) {
        if (*p < L'0' || *p > L'9') return false;
        value = value * 10 + (*p - L'0');
        if (value > kMaxFrames) return false;
    }
    if (value < 1) return false;
    frames = static_cast<int>(value);
    return true;
}

}  // namespace

int wmain(int argc, wchar_t **argv) {
    if (argc != 4) {
        std::wcerr << L"usage: dq8-movie-cleaner <input.rgb> <output.rgb> <frames>\n";
        return 1;
    }

    int frames = 0;
    if (!parseFrameCount(argv[3], frames)) {
        std::wcerr << L"dq8-movie-cleaner: frames must be a whole number from 1 to " << kMaxFrames
                   << L", not '" << argv[3] << L"'\n";
        return 1;
    }

    try {
        Clip clip;
        if (!readClip(argv[1], frames, clip)) return 2;
        buildLuma(clip);
        const std::vector<std::uint8_t> out = cleanClip(clip);
        if (!writeClip(argv[2], out)) {
            std::wcerr << L"dq8-movie-cleaner: cannot write output " << argv[2] << L"\n";
            return 3;
        }
    } catch (const std::bad_alloc &) {
        std::wcerr << L"dq8-movie-cleaner: out of memory\n";
        return 4;
    } catch (const std::exception &) {
        std::wcerr << L"dq8-movie-cleaner: internal error\n";
        return 4;
    }
    return 0;
}
