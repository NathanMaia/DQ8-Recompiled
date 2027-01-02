// HD texture pack for the SDL GPU backend. The pack (gs_texture_pack.h) names the
// regions of the game's textures that have replacement art. A sprite that reads all of such
// a region (or part of a parcial one), from a texture the cache holds, is drawn from the
// replacement's own texture at textureScale times the texel density; everything else keeps
// the PS2's texels.
//
// Replacements are keyed by content, not by address: a region's key comes from its
// tile hashes (GsTextureCache::tileHashesFor), so two contents that alternate at one
// address each keep their texture, and a changed region falls back to the original at
// once. PNGs are decoded on a loader thread (SDL_LoadPNG) and uploaded a few megabytes a
// frame. Until a PNG is ready the sprite draws the original. A PNG that is missing, does
// not decode or has the wrong size keeps the original until a refresh looks for it again
// (retryMissing, or SdlGpuBackend::requestHdTexturePackRefresh).
//
// The same class captures a pack: with a capture folder set, each declared region a draw
// reads whole is written once as RGBA, for tools/hdtex to upscale. A sprite that reads
// part of a region neither replaces nor captures it, unless the region is marked parcial
// and its texture is indexed: then the region is replaced for that sprite, and a part read
// captures the whole region. The key is always the whole region's.
#pragma once

#include "gfx/gs/gs_texture_pack.h"

#include <SDL3/SDL_gpu.h>

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace dq8::gfx {

class SdlGpuDevice;

// Decoded images in RAM at once (queued, decoding or waiting for upload). Each one is
// reserved at its real size, width x height x 4 from its PNG header, when it is queued.
inline constexpr uint64_t kHdTexturePackDecodeBytes = 256ull << 20;
// Upload bytes a frame may start. One texture larger than this still goes up, alone, in a frame.
inline constexpr uint64_t kHdTexturePackUploadBytesPerFrame = 4ull << 20;
// Replacement textures kept on the GPU. The least recently drawn is freed first.
inline constexpr uint64_t kHdTexturePackCacheBytes = 192ull << 20;

// The three budgets above, as a pack holds them. Tests lower them so that a few textures
// reach a budget.
struct SdlGpuTexturePackLimits {
    uint64_t decodeBytes = kHdTexturePackDecodeBytes;
    uint64_t uploadBytesPerFrame = kHdTexturePackUploadBytesPerFrame;
    uint64_t cacheBytes = kHdTexturePackCacheBytes;
};

struct SdlGpuTexturePackStats {
    uint64_t uploads = 0u;
    uint64_t evictions = 0u;
    uint64_t decodeFailures = 0u;
    uint64_t captures = 0u;
};

class SdlGpuTexturePack {
public:
    // Command buffer for the uploads a frame records, and the flush that must run
    // before a texture is freed while draws may still sample it. Both are optional
    // only for the pure parts; find() needs the first.
    using CommandsHook = std::function<SDL_GPUCommandBuffer *(std::string &)>;
    using FlushHook = std::function<bool()>;

    explicit SdlGpuTexturePack(SdlGpuDevice &device);
    ~SdlGpuTexturePack();

    SdlGpuTexturePack(const SdlGpuTexturePack &) = delete;
    SdlGpuTexturePack &operator=(const SdlGpuTexturePack &) = delete;

    void setHooks(CommandsHook commands, FlushHook flush);

    // The PNG root: <folder>/<group>/<key>.png. Reads <folder>/regioes.txt unless a
    // regions file was given with setRegionsFile. A folder with no regioes.txt declares
    // the built-in regions (kTexturePackBuiltinRegions), and a note says so. False with
    // `error` when the index cannot be read; the pack then replaces nothing.
    bool setFolder(const std::filesystem::path &folder, std::string &error);
    // Reads this regions file instead of <folder>/regioes.txt, whichever folder is set.
    bool setRegionsFile(const std::filesystem::path &file, std::string &error);
    bool hasIndex() const { return m_indexLoaded; }
    const GsTexturePackIndex &index() const { return m_index; }
    // Warnings from the last regions file read; each names its line. A note comes first
    // when the built-in regions stand in for a missing regioes.txt.
    const std::vector<std::string> &warnings() const { return m_warnings; }

    // Decode on the calling thread and upload at once, with no frame budget. For replays,
    // where a frame must not depend on when a loader thread finished.
    void setSynchronous(bool synchronous) { m_synchronous = synchronous; }

    // Replaces the budgets. The budget is read where it is needed, so the change applies
    // to the next request, upload or eviction.
    void setLimits(const SdlGpuTexturePackLimits &limits) { m_limits = limits; }

    // Tests only. While paused, the loader thread takes no request, so a queued decode waits
    // until the pause is lifted.
    void setLoaderPaused(bool paused);
    // Tests only. Returns once the loader has nothing in flight and no request is left for it
    // to take: a paused loader is idle once its current decode, if any, is done.
    void waitForLoader();

    // Turns capture on: each region passed to capture() is written under this folder.
    void setCaptureFolder(const std::filesystem::path &folder) { m_captureFolder = folder; }
    bool capturing() const { return !m_captureFolder.empty(); }
    // True while the region of this group and key has not been captured in this session.
    bool capturePending(const std::string &group, uint64_t key) const {
        return m_captured.count(recordName(group, key)) == 0u;
    }

    // Starts a frame: the upload budget is refilled.
    void beginFrame() { m_uploadedThisFrame = 0u; }

    // The replacement texture for the region `cell` whose content has `key`, or null
    // while there is none (no PNG, not decoded yet, or refused). `style` picks the button
    // variant of the region (gsTexturePackVariantGroup), which replaces the base once it is on
    // the GPU. Until then the base stands only while it is on the GPU too, and nothing is asked
    // of it. `scale` is set with the texture's texel density. False with `error` set only on a
    // failure that stops the frame, such as a flush that fails.
    bool find(const GsTexturePackCell &cell, uint64_t key, GsButtonIcons style,
              SDL_GPUTexture *&texture, uint32_t &scale, std::string &error);

    // True unless find() would certainly return null for `cell` with `key` and `style` for want
    // of a PNG: the base's PNG or the style's variant is there, or is not looked at yet, or was
    // refused. It makes the records find() makes, and decodes and uploads nothing. False also
    // with no index or no folder.
    bool hasReplacement(const GsTexturePackCell &cell, uint64_t key, GsButtonIcons style);

    // Writes the RGBA8 texels of a declared region (cell.rect, alpha on the GS scale) as
    // <captureFolder>/<group>/<key>_<w>x<h>.png, once per key and never over an existing
    // file. False with `error` set when the write fails.
    bool capture(const GsTexturePackCell &cell, uint64_t key, const std::vector<uint8_t> &rgba,
                 std::string &error);

    // Frees the replacement textures. Records keep what the PNGs were, so a missing or
    // refused PNG is not looked at again until retryMissing; a texture that was freed is
    // decoded anew. Callers flush any queued draw first, as for the HD font.
    void release();
    // Puts the records with no replacement (Missing, Failed) back to Unknown, so that their
    // PNG is looked for again on the next draw. Textures on the GPU and decodes in flight are
    // kept, and nothing is freed or queued.
    void retryMissing();
    // True when the regions file has changed since the index was read: its bytes differ, or
    // it appeared or went. Such a pack has to be made anew to read the new index.
    bool regionsChanged() const;

    const SdlGpuTexturePackStats &stats() const { return m_stats; }
    uint64_t cacheBytes() const { return m_cacheBytes; }

private:
    enum class State : uint8_t {
        Unknown,  // not looked at yet
        Missing,  // no PNG: the original stays
        Failed,   // the PNG did not decode, had the wrong size, or could not be uploaded
        Wanted,   // a PNG exists and needs decoding, or decoding again after an eviction
        Queued,   // handed to the loader thread, or decoded and waiting for upload
        Ready,    // on the GPU
    };

    struct Record {
        State state = State::Unknown;
        std::string group;
        uint64_t key = 0u;
        std::filesystem::path path;
        uint32_t regionWidth = 0u;
        uint32_t regionHeight = 0u;
        // Width x height x 4 of the PNG, from its header, once that header has been read.
        uint64_t reservedBytes = 0u;
        SDL_GPUTexture *texture = nullptr;
        uint32_t scale = 0u;
        uint64_t bytes = 0u;
        uint64_t lastUsed = 0u;
    };

    struct Decoded {
        std::string name;
        bool ok = false;
        uint32_t width = 0u;
        uint32_t height = 0u;
        uint32_t scale = 0u;
        std::vector<uint8_t> rgba;
        uint64_t reserved = 0u;
    };

    struct Request {
        std::string name;
        std::filesystem::path path;
        uint32_t regionWidth = 0u;
        uint32_t regionHeight = 0u;
        uint64_t reserved = 0u;
    };

    // Takes the snapshot of m_regionsFile that regionsChanged compares with.
    void snapshotRegions();
    static std::string recordName(const std::string &group, uint64_t key);
    // Decodes the PNG at `path` into `out`. False, out.ok false, unless it decodes to
    // exactly `reserved` bytes at a size the region takes (gsTexturePackScale).
    static bool decodeFile(const std::filesystem::path &path, uint32_t regionWidth,
                           uint32_t regionHeight, uint64_t reserved, Decoded &out);
    // Sizes the record's PNG from its header: the bytes a decode reserves, in `reserved`.
    // False, with the record Failed and counted, when the PNG is not a size the region
    // takes, or its texels would not fit the cache or the decode budget.
    // Looks for the PNG of a record that has not been looked at: Wanted when it is there, else Missing.
    // `group` is the record's own group: the cell's, or a button variant's.
    void classify(Record &record, const std::string &group, const GsTexturePackCell &cell, uint64_t key);
    bool admit(Record &record, uint64_t &reserved);
    // Asks for the decode of a Wanted record: admits it (Failed when refused), then decodes it at
    // once when synchronous, or queues it for the loader. False with `error` set when the frame
    // cannot go on.
    bool request(const std::string &name, Record &record, std::string &error);
    void loaderMain();
    void startLoader();
    void stopLoader();
    bool requestDecode(const std::string &name, Record &record, uint64_t reserved);
    // Moves what the loader finished into m_pending and uploads it in order, while the
    // budget allows. False with `error` set on a fatal failure.
    bool pump(std::string &error);
    // True when `decoded` is done (on the GPU or refused); false when it waits for budget.
    bool upload(Decoded &decoded, std::string &error, bool &fatal);
    bool makeRoom(uint64_t bytes, const std::string &keep, std::string &error);
    SDL_GPUTexture *createTexture(SDL_GPUCommandBuffer *commands, uint32_t width, uint32_t height,
                                  const std::vector<uint8_t> &rgba, std::string &error);

    SdlGpuDevice &m_device;
    SdlGpuTexturePackLimits m_limits;
    CommandsHook m_commands;
    FlushHook m_flush;
    GsTexturePackIndex m_index;
    std::vector<std::string> m_warnings;
    bool m_indexLoaded = false;
    bool m_regionsOverride = false;
    std::filesystem::path m_regionsFile;
    // The regions file as the index was read: whether it existed, and its bytes.
    bool m_regionsExisted = false;
    std::string m_regionsText;
    std::filesystem::path m_folder;
    std::filesystem::path m_captureFolder;
    bool m_synchronous = false;
    // An upload that failed is named once; the texture stays the original.
    bool m_reportedFailure = false;

    std::unordered_map<std::string, Record> m_records;
    std::unordered_set<std::string> m_captured;
    uint64_t m_clock = 0u;
    uint64_t m_cacheBytes = 0u;
    uint64_t m_uploadedThisFrame = 0u;
    uint64_t m_decodeReserved = 0u;
    std::deque<Decoded> m_pending;
    SdlGpuTexturePackStats m_stats{};

    // The loader thread decodes queued requests and hands the results back under m_mutex.
    std::mutex m_mutex;
    std::condition_variable m_wake;
    std::deque<Request> m_requests;
    std::deque<Decoded> m_ready;
    bool m_stopLoader = false;
    bool m_loaderPaused = false;
    bool m_decoding = false;
    std::condition_variable m_idle;
    std::thread m_thread;
};

} // namespace dq8::gfx
