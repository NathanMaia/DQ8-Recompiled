#include "gfx/backends/sdlgpu/sdlgpu_texpack.h"

#include "gfx/backends/sdlgpu/sdlgpu_device.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <limits>
#include <system_error>
#include <utility>

namespace dq8::gfx {

namespace {

// The path as UTF-8, which SDL takes. path::string() would throw for a name the ANSI
// code page cannot hold.
std::string utf8Path(const std::filesystem::path &path) {
    const std::u8string text = path.u8string();
    return std::string(text.begin(), text.end());
}

// The width and height the PNG at `path` declares in its IHDR. False when the file cannot
// be read or does not start with one. Reads 24 bytes, not the image.
bool pngSizeOf(const std::filesystem::path &path, uint32_t &width, uint32_t &height) {
    std::ifstream file(path, std::ios::binary);
    if (!file)
        return false;
    uint8_t header[24] = {};
    file.read(reinterpret_cast<char *>(header), sizeof(header));
    if (file.gcount() != static_cast<std::streamsize>(sizeof(header)))
        return false;
    return gsTexturePackPngSize(header, sizeof(header), width, height);
}

// The bytes of `file`. False when it cannot be read.
bool readFileBytes(const std::filesystem::path &file, std::string &bytes) {
    std::ifstream stream(file, std::ios::binary);
    if (!stream)
        return false;
    bytes.assign(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
    return !stream.bad();
}

} // namespace

std::string SdlGpuTexturePack::recordName(const std::string &group, uint64_t key) {
    return group + "/" + gsTexturePackKeyName(key);
}

// Decodes one PNG into RGBA8 with the alpha on the GS scale. False when the file does not
// decode, when its size fits no scale of the region (gsTexturePackScale), or when the
// decoded texels are not `reserved` bytes: the file changed after its header was read.
bool SdlGpuTexturePack::decodeFile(const std::filesystem::path &path, uint32_t regionWidth,
                                   uint32_t regionHeight, uint64_t reserved, Decoded &out) {
    out.ok = false;
    SDL_Surface *loaded = SDL_LoadPNG(utf8Path(path).c_str());
    if (!loaded)
        return false;
    if (loaded->w <= 0 || loaded->h <= 0) {
        SDL_DestroySurface(loaded);
        return false;
    }
    const auto width = static_cast<uint32_t>(loaded->w);
    const auto height = static_cast<uint32_t>(loaded->h);
    const uint32_t scale = gsTexturePackScale(regionWidth, regionHeight, width, height);
    if (scale == 0u || uint64_t{width} * height * 4u != reserved) {
        SDL_DestroySurface(loaded);
        return false;
    }
    SDL_Surface *rgba = SDL_ConvertSurface(loaded, SDL_PIXELFORMAT_RGBA32);
    SDL_DestroySurface(loaded);
    if (!rgba)
        return false;
    out.rgba.resize(static_cast<size_t>(width) * height * 4u);
    const auto *source = static_cast<const uint8_t *>(rgba->pixels);
    for (uint32_t y = 0u; y < height; ++y)
        std::memcpy(out.rgba.data() + static_cast<size_t>(y) * width * 4u,
                    source + static_cast<size_t>(y) * static_cast<size_t>(rgba->pitch),
                    static_cast<size_t>(width) * 4u);
    SDL_DestroySurface(rgba);
    gsTexturePackAlphaFromPngRgba(out.rgba.data(), static_cast<size_t>(width) * height);
    out.width = width;
    out.height = height;
    out.scale = scale;
    out.ok = true;
    return true;
}

SdlGpuTexturePack::SdlGpuTexturePack(SdlGpuDevice &device) : m_device(device) {}

SdlGpuTexturePack::~SdlGpuTexturePack() {
    stopLoader();
    // The owner releases the textures before the device goes; this only frees what is left.
    if (m_device.valid()) {
        for (auto &entry : m_records)
            if (entry.second.texture)
                SDL_ReleaseGPUTexture(m_device.handle(), entry.second.texture);
    }
}

void SdlGpuTexturePack::setHooks(CommandsHook commands, FlushHook flush) {
    m_commands = std::move(commands);
    m_flush = std::move(flush);
}

bool SdlGpuTexturePack::setFolder(const std::filesystem::path &folder, std::string &error) {
    m_folder = folder;
    if (m_regionsOverride)
        return m_indexLoaded;
    m_regionsFile = folder / "regioes.txt";
    snapshotRegions();
    m_warnings.clear();
    // A folder with no regioes.txt (a clean install) declares the built-in regions, and says
    // so. A regions file that is there but refused is still an error, from load().
    std::error_code ec;
    if (!std::filesystem::exists(m_regionsFile, ec) && !ec) {
        m_warnings.push_back("regioes.txt not found in " + utf8Path(folder) +
                             ", using the built-in regions (tools/hdtex/regioes.txt)");
        m_indexLoaded = m_index.parse(kTexturePackBuiltinRegions, m_warnings, error);
        return m_indexLoaded;
    }
    m_indexLoaded = m_index.load(m_regionsFile, m_warnings, error);
    return m_indexLoaded;
}

bool SdlGpuTexturePack::setRegionsFile(const std::filesystem::path &file, std::string &error) {
    m_regionsOverride = true;
    m_regionsFile = file;
    snapshotRegions();
    m_warnings.clear();
    m_indexLoaded = m_index.load(file, m_warnings, error);
    return m_indexLoaded;
}

bool SdlGpuTexturePack::find(const GsTexturePackCell &cell, uint64_t key, GsButtonIcons style,
                             SDL_GPUTexture *&texture, uint32_t &scale, std::string &error) {
    texture = nullptr;
    scale = 0u;
    if (!m_indexLoaded || m_folder.empty())
        return true;
    // A button style with a variant of the region asks for the variant first. It is a record of
    // its own, under the same key, and it is looked at and decoded like any other record.
    const std::string variantGroup = gsTexturePackVariantGroup(cell.group, style);
    Record *variant = nullptr;
    if (!variantGroup.empty()) {
        const std::string variantName = recordName(variantGroup, key);
        variant = &m_records[variantName];
        if (variant->state == State::Unknown)
            classify(*variant, variantGroup, cell, key);
        if (!request(variantName, *variant, error))
            return false;
    }
    // Which record may show. A ready variant is the replacement, and the base is not looked at.
    // While the variant is Wanted or Queued, the base shows only when it is on the GPU already,
    // and nothing is asked of it. Otherwise (no variant, or it is missing or refused) the base
    // is the replacement, as it always was. Records are never erased, so these pointers stay valid.
    const std::string name = recordName(cell.group, key);
    Record *base = nullptr;
    if (variant && variant->state == State::Ready) {
        // Kept for this frame, so that the pump does not free it.
        variant->lastUsed = ++m_clock;
    } else if (variant && (variant->state == State::Wanted || variant->state == State::Queued)) {
        const auto found = m_records.find(name);
        if (found != m_records.end()) {
            base = &found->second;
            if (base->state == State::Ready)
                base->lastUsed = ++m_clock;  // kept for this frame, so that the pump does not free it
        }
    } else {
        base = &m_records[name];
        if (base->state == State::Unknown)
            classify(*base, cell.group, cell, key);
        if (!request(name, *base, error))
            return false;
    }
    if (!pump(error))
        return false;
    // What the GPU holds after the pump: the variant when it is ready, else the base.
    Record *shown = (variant && variant->state == State::Ready) ? variant : base;
    if (shown && shown->state == State::Ready) {
        shown->lastUsed = ++m_clock;
        texture = shown->texture;
        scale = shown->scale;
    }
    return true;
}

void SdlGpuTexturePack::classify(Record &record, const std::string &group, const GsTexturePackCell &cell,
                                 uint64_t key) {
    record.group = group;
    record.key = key;
    record.path = gsTexturePackPngPath(m_folder, group, key);
    record.regionWidth = cell.rect.width();
    record.regionHeight = cell.rect.height();
    std::error_code ec;
    const bool present = std::filesystem::is_regular_file(record.path, ec);
    record.state = present ? State::Wanted : State::Missing;
}

bool SdlGpuTexturePack::hasReplacement(const GsTexturePackCell &cell, uint64_t key, GsButtonIcons style) {
    if (!m_indexLoaded || m_folder.empty())
        return false;
    // The base is tested first. Missing is the only state with no PNG behind it; a refused, queued
    // or ready one is kept. The style's variant is a replacement when it is not Missing either.
    Record &record = m_records[recordName(cell.group, key)];
    if (record.state == State::Unknown)
        classify(record, cell.group, cell, key);
    if (record.state != State::Missing)
        return true;
    const std::string variantGroup = gsTexturePackVariantGroup(cell.group, style);
    if (variantGroup.empty())
        return false;
    Record &variant = m_records[recordName(variantGroup, key)];
    if (variant.state == State::Unknown)
        classify(variant, variantGroup, cell, key);
    return variant.state != State::Missing;
}

bool SdlGpuTexturePack::admit(Record &record, uint64_t &reserved) {
    reserved = 0u;
    if (record.reservedBytes == 0u) {
        uint32_t width = 0u;
        uint32_t height = 0u;
        if (pngSizeOf(record.path, width, height) &&
            gsTexturePackScale(record.regionWidth, record.regionHeight, width, height) != 0u)
            record.reservedBytes = uint64_t{width} * height * 4u;
    }
    reserved = record.reservedBytes;
    if (reserved != 0u && reserved <= m_limits.cacheBytes && reserved <= m_limits.decodeBytes)
        return true;
    // Not a size the region takes, or too large for the cache or the decode budget.
    record.state = State::Failed;
    ++m_stats.decodeFailures;
    return false;
}

bool SdlGpuTexturePack::request(const std::string &name, Record &record, std::string &error) {
    if (record.state != State::Wanted)
        return true;
    uint64_t reserved = 0u;
    // A refused record is Failed here, and the original stays.
    if (!admit(record, reserved))
        return true;
    if (!m_synchronous)
        return requestDecode(name, record, reserved);
    Decoded decoded;
    decoded.name = name;
    decoded.ok = decodeFile(record.path, record.regionWidth, record.regionHeight, reserved, decoded);
    // Without the frame budget, upload() is done or fatal.
    bool fatal = false;
    upload(decoded, error, fatal);
    return !fatal;
}

bool SdlGpuTexturePack::requestDecode(const std::string &name, Record &record, uint64_t reserved) {
    // Without room the record stays Wanted, and the next draw asks again.
    if (m_decodeReserved + reserved > m_limits.decodeBytes)
        return true;
    if (!m_thread.joinable())
        startLoader();
    m_decodeReserved += reserved;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_requests.push_back(Request{name, record.path, record.regionWidth, record.regionHeight, reserved});
    }
    m_wake.notify_one();
    record.state = State::Queued;
    return true;
}

void SdlGpuTexturePack::startLoader() {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_stopLoader = false;
    }
    m_thread = std::thread(&SdlGpuTexturePack::loaderMain, this);
}

void SdlGpuTexturePack::stopLoader() {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_stopLoader = true;
    }
    m_wake.notify_all();
    if (m_thread.joinable())
        m_thread.join();
    m_thread = {};
}

void SdlGpuTexturePack::loaderMain() {
    std::unique_lock<std::mutex> lock(m_mutex);
    for (;;) {
        m_wake.wait(lock, [this] { return m_stopLoader || (!m_loaderPaused && !m_requests.empty()); });
        if (m_stopLoader)
            return;
        Request request = std::move(m_requests.front());
        m_requests.pop_front();
        m_decoding = true;
        lock.unlock();
        Decoded decoded;
        decoded.name = request.name;
        decoded.reserved = request.reserved;
        decodeFile(request.path, request.regionWidth, request.regionHeight, request.reserved, decoded);
        lock.lock();
        m_ready.push_back(std::move(decoded));
        m_decoding = false;
        m_idle.notify_all();
    }
}

void SdlGpuTexturePack::setLoaderPaused(bool paused) {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_loaderPaused = paused;
    }
    m_wake.notify_all();
    m_idle.notify_all();
}

void SdlGpuTexturePack::waitForLoader() {
    std::unique_lock<std::mutex> lock(m_mutex);
    m_idle.wait(lock, [this] { return !m_decoding && (m_requests.empty() || m_loaderPaused); });
}

bool SdlGpuTexturePack::pump(std::string &error) {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        while (!m_ready.empty()) {
            m_pending.push_back(std::move(m_ready.front()));
            m_ready.pop_front();
        }
    }
    while (!m_pending.empty()) {
        bool fatal = false;
        if (!upload(m_pending.front(), error, fatal)) {
            if (fatal)
                return false;
            break;
        }
        m_decodeReserved -= m_pending.front().reserved;
        m_pending.pop_front();
    }
    return true;
}

// Done (true) when the record is Ready or Failed. False when the budget holds it back
// (fatal stays false) or when the frame cannot go on (fatal set, error filled).
bool SdlGpuTexturePack::upload(Decoded &decoded, std::string &error, bool &fatal) {
    fatal = false;
    Record &record = m_records[decoded.name];
    if (!decoded.ok) {
        record.state = State::Failed;
        ++m_stats.decodeFailures;
        return true;
    }
    const uint64_t bytes = decoded.rgba.size();
    if (!m_synchronous && m_uploadedThisFrame > 0u &&
        m_uploadedThisFrame + bytes > m_limits.uploadBytesPerFrame)
        return false;
    if (bytes > m_limits.cacheBytes) {
        record.state = State::Failed;
        ++m_stats.decodeFailures;
        return true;
    }
    if (!makeRoom(bytes, decoded.name, error)) {
        fatal = true;
        return false;
    }
    if (!m_commands) {
        error = "hd texture pack: no command buffer provider";
        fatal = true;
        return false;
    }
    SDL_GPUCommandBuffer *commands = m_commands(error);
    if (!commands) {
        fatal = true;
        return false;
    }
    SDL_GPUTexture *texture = createTexture(commands, decoded.width, decoded.height, decoded.rgba, error);
    if (!texture) {
        record.state = State::Failed;
        if (!m_reportedFailure) {
            m_reportedFailure = true;
            std::fprintf(stderr, "[hdtex] replacement texture not uploaded, drawing the original: %s\n",
                         error.c_str());
        }
        return true;
    }
    record.texture = texture;
    record.scale = decoded.scale;
    record.bytes = bytes;
    record.lastUsed = ++m_clock;
    record.state = State::Ready;
    m_cacheBytes += bytes;
    m_uploadedThisFrame += bytes;
    ++m_stats.uploads;
    return true;
}

// Frees least recently drawn textures until `bytes` more fit. The queued draws may
// sample a texture about to be freed, so they are flushed first.
bool SdlGpuTexturePack::makeRoom(uint64_t bytes, const std::string &keep, std::string &error) {
    if (m_cacheBytes + bytes <= m_limits.cacheBytes)
        return true;
    bool flushed = false;
    while (m_cacheBytes + bytes > m_limits.cacheBytes) {
        Record *victim = nullptr;
        for (auto &entry : m_records) {
            Record &candidate = entry.second;
            if (candidate.state != State::Ready || entry.first == keep)
                continue;
            if (!victim || candidate.lastUsed < victim->lastUsed)
                victim = &candidate;
        }
        if (!victim) {
            error = "hd texture pack: no texture left to free";
            return false;
        }
        if (!flushed) {
            flushed = true;
            if (m_flush && !m_flush()) {
                error = "hd texture pack: flush before freeing a texture failed";
                return false;
            }
        }
        SDL_ReleaseGPUTexture(m_device.handle(), victim->texture);
        m_cacheBytes -= victim->bytes;
        victim->texture = nullptr;
        victim->bytes = 0u;
        victim->state = State::Wanted;
        ++m_stats.evictions;
    }
    return true;
}

SDL_GPUTexture *SdlGpuTexturePack::createTexture(SDL_GPUCommandBuffer *commands, uint32_t width,
                                                 uint32_t height, const std::vector<uint8_t> &rgba,
                                                 std::string &error) {
    SDL_GPUDevice *device = m_device.handle();
    const uint64_t bytes = static_cast<uint64_t>(width) * height * 4u;
    if (!device || !commands || rgba.size() != bytes || bytes > std::numeric_limits<uint32_t>::max()) {
        error = "hd texture pack: no device, command buffer or texels";
        return nullptr;
    }
    SDL_GPUTextureCreateInfo info{};
    info.type = SDL_GPU_TEXTURETYPE_2D;
    info.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    info.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
    info.width = width;
    info.height = height;
    info.layer_count_or_depth = 1u;
    info.num_levels = 1u;
    SDL_GPUTexture *texture = SDL_CreateGPUTexture(device, &info);
    if (!texture) {
        error = std::string("SDL_CreateGPUTexture(hd texture): ") + SDL_GetError();
        return nullptr;
    }
    SDL_GPUTransferBufferCreateInfo transferInfo{};
    transferInfo.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
    transferInfo.size = static_cast<Uint32>(bytes);
    SDL_GPUTransferBuffer *transfer = SDL_CreateGPUTransferBuffer(device, &transferInfo);
    if (!transfer) {
        error = std::string("SDL_CreateGPUTransferBuffer(hd texture): ") + SDL_GetError();
        SDL_ReleaseGPUTexture(device, texture);
        return nullptr;
    }
    void *mapped = SDL_MapGPUTransferBuffer(device, transfer, false);
    if (!mapped) {
        error = std::string("SDL_MapGPUTransferBuffer(hd texture): ") + SDL_GetError();
        SDL_ReleaseGPUTransferBuffer(device, transfer);
        SDL_ReleaseGPUTexture(device, texture);
        return nullptr;
    }
    std::memcpy(mapped, rgba.data(), rgba.size());
    SDL_UnmapGPUTransferBuffer(device, transfer);
    SDL_GPUCopyPass *copy = SDL_BeginGPUCopyPass(commands);
    if (!copy) {
        error = std::string("SDL_BeginGPUCopyPass(hd texture): ") + SDL_GetError();
        SDL_ReleaseGPUTransferBuffer(device, transfer);
        SDL_ReleaseGPUTexture(device, texture);
        return nullptr;
    }
    SDL_GPUTextureTransferInfo from{};
    from.transfer_buffer = transfer;
    from.pixels_per_row = width;
    from.rows_per_layer = height;
    SDL_GPUTextureRegion to{};
    to.texture = texture;
    to.w = width;
    to.h = height;
    to.d = 1u;
    SDL_UploadToGPUTexture(copy, &from, &to, false);
    SDL_EndGPUCopyPass(copy);
    // SDL frees the buffer once the copy it records has run.
    SDL_ReleaseGPUTransferBuffer(device, transfer);
    return texture;
}

bool SdlGpuTexturePack::capture(const GsTexturePackCell &cell, uint64_t key,
                                const std::vector<uint8_t> &rgba, std::string &error) {
    if (!capturing())
        return true;
    const std::string name = recordName(cell.group, key);
    if (m_captured.count(name) != 0u)
        return true;
    // Remembered before the write, so a failure is reported once, not on every draw.
    m_captured.insert(name);
    const uint32_t width = cell.rect.width();
    const uint32_t height = cell.rect.height();
    if (width == 0u || height == 0u || rgba.size() != static_cast<size_t>(width) * height * 4u) {
        error = "hd texture capture: the texels do not match the region";
        return false;
    }
    // The PNG carries alpha 0..255 for the GS's 0..0x80. An alpha above 0x80 would be clipped
    // on the way, so the region is not written at all: a capture is only ever the GS's texels.
    for (size_t i = 0u; i < static_cast<size_t>(width) * height; ++i) {
        if (rgba[i * 4u + 3u] > 0x80u) {
            error = "hd texture capture: " + name + " has a texel with alpha above 0x80 (the GS scale); "
                    "it is not written";
            return false;
        }
    }
    std::error_code ec;
    const std::filesystem::path dir = m_captureFolder / cell.group;
    std::filesystem::create_directories(dir, ec);
    if (ec) {
        error = "hd texture capture: cannot create " + utf8Path(dir);
        return false;
    }
    std::filesystem::path finalPath = dir / (gsTexturePackKeyName(key) + "_" + std::to_string(width) +
                                             "x" + std::to_string(height) + ".png");
    if (std::filesystem::exists(finalPath, ec))
        return true;
    // The texels carry alpha on the GS scale, 0..0x80; the PNG carries 0..255.
    std::vector<uint8_t> pixels(rgba);
    const size_t count = static_cast<size_t>(width) * height;
    for (size_t i = 0u; i < count; ++i) {
        const uint32_t alpha = pixels[i * 4u + 3u];
        pixels[i * 4u + 3u] = static_cast<uint8_t>(std::min<uint32_t>(255u, (alpha * 255u + 64u) / 128u));
    }
    SDL_Surface *surface = SDL_CreateSurfaceFrom(static_cast<int>(width), static_cast<int>(height),
                                                 SDL_PIXELFORMAT_RGBA32, pixels.data(),
                                                 static_cast<int>(width * 4u));
    if (!surface) {
        error = std::string("SDL_CreateSurfaceFrom(capture): ") + SDL_GetError();
        return false;
    }
    std::filesystem::path tempPath = finalPath;
    tempPath += ".tmp";
    const bool saved = SDL_SavePNG(surface, utf8Path(tempPath).c_str());
    SDL_DestroySurface(surface);
    if (!saved) {
        error = std::string("SDL_SavePNG(capture): ") + SDL_GetError();
        std::filesystem::remove(tempPath, ec);
        return false;
    }
    std::filesystem::rename(tempPath, finalPath, ec);
    if (ec) {
        error = "hd texture capture: cannot finish " + utf8Path(finalPath);
        std::filesystem::remove(tempPath, ec);
        return false;
    }
    ++m_stats.captures;
    return true;
}

void SdlGpuTexturePack::release() {
    for (auto &entry : m_records) {
        Record &record = entry.second;
        if (record.state != State::Ready)
            continue;
        if (record.texture && m_device.valid())
            SDL_ReleaseGPUTexture(m_device.handle(), record.texture);
        record.texture = nullptr;
        record.bytes = 0u;
        record.state = State::Wanted;
    }
    m_cacheBytes = 0u;
}

// Only Missing and Failed records change. Neither holds a texture or a decode in flight, so
// nothing here touches the GPU or the loader's requests.
void SdlGpuTexturePack::retryMissing() {
    for (auto &entry : m_records) {
        Record &record = entry.second;
        if (record.state != State::Missing && record.state != State::Failed)
            continue;
        // The header is read again too: the PNG may have been replaced by one of another size.
        record.state = State::Unknown;
        record.reservedBytes = 0u;
    }
}

void SdlGpuTexturePack::snapshotRegions() {
    std::error_code ec;
    m_regionsExisted = std::filesystem::is_regular_file(m_regionsFile, ec);
    m_regionsText.clear();
    if (m_regionsExisted && !readFileBytes(m_regionsFile, m_regionsText))
        m_regionsText.clear();
}

bool SdlGpuTexturePack::regionsChanged() const {
    std::error_code ec;
    const bool exists = std::filesystem::is_regular_file(m_regionsFile, ec);
    if (exists != m_regionsExisted)
        return true;
    if (!exists)
        return false;
    std::string bytes;
    return !readFileBytes(m_regionsFile, bytes) || bytes != m_regionsText;
}

} // namespace dq8::gfx
