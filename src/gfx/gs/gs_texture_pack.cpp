#include "gfx/gs/gs_texture_pack.h"

#include <algorithm>
#include <bit>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <exception>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <new>
#include <string>
#include <system_error>
#include <utility>

namespace dq8::gfx {

namespace {

// FNV-1a 64 constants, the same ones GsTextureCache uses. The region key is FNV over
// the tile hashes below.
constexpr uint64_t kFnvOffset = 1469598103934665603ull;
constexpr uint64_t kFnvPrime = 1099511628211ull;

// XXH64 constants. The tile hash mixes each 64-bit word with an XXH64 round and
// finishes with the XXH64 avalanche.
constexpr uint64_t kPrime64_1 = 0x9E3779B185EBCA87ull;
constexpr uint64_t kPrime64_2 = 0xC2B2AE3D27D4EB4Full;
constexpr uint64_t kPrime64_3 = 0x165667B19E3779F9ull;
constexpr uint64_t kPrime64_5 = 0x27D4EB2F165667C5ull;
// Start state of every tile hash.
constexpr uint64_t kTileSeed = kPrime64_5;

// Words are read in host order, which is little-endian on every platform this project
// builds for. The assertion keeps that assumption visible.
static_assert(std::endian::native == std::endian::little,
              "gs_texture_pack reads 64-bit words in host order and needs little-endian");

uint64_t rotl64(uint64_t x, uint32_t r) {
    return (x << r) | (x >> (64u - r));
}

// One XXH64 round: add, rotate, multiply. For a fixed state, a different word gives a
// different result, and for a fixed word, a different state does; so one changed word
// always changes the result. A multiply by an odd constant only moves a bit upward, so
// a change at bit 63 would stay at bit 63. The rotate carries it down to bit 30, and
// the next multiply spreads it.
uint64_t mixWord(uint64_t acc, uint64_t word) {
    acc += word * kPrime64_2;
    acc = rotl64(acc, 31u);
    return acc * kPrime64_1;
}

// XXH64 final avalanche: every input bit reaches every output bit.
uint64_t avalanche(uint64_t h) {
    h ^= h >> 33u;
    h *= kPrime64_2;
    h ^= h >> 29u;
    h *= kPrime64_3;
    h ^= h >> 32u;
    return h;
}

// The n bytes at p (1 to 8) as a word, least significant byte first; the rest is zero.
uint64_t loadWord(const uint8_t *p, size_t n) {
    uint64_t word = 0u;
    std::memcpy(&word, p, n);
    return word;
}

// Feeds size bytes of one row into the tile state. Each full word is one mixWord step.
// A last partial word is zero-padded, and its byte count goes into the top byte, so a
// tail of n bytes never leads to the same state as a tail of another length.
uint64_t hashTileBytes(uint64_t acc, const uint8_t *data, size_t size) {
    size_t i = 0u;
    for (; i + 8u <= size; i += 8u)
        acc = mixWord(acc, loadWord(data + i, 8u));
    if (i < size) {
        const size_t tail = size - i;
        acc = mixWord(acc, loadWord(data + i, tail) ^ (static_cast<uint64_t>(tail) << 56u));
    }
    return acc;
}

// Feeds the low `bytes` bytes of value into an FNV-1a state, least significant first.
uint64_t fnvLittleEndian(uint64_t hash, uint64_t value, uint32_t bytes) {
    for (uint32_t i = 0u; i < bytes; ++i)
        hash = (hash ^ static_cast<uint8_t>(value >> (8u * i))) * kFnvPrime;
    return hash;
}

bool contains(const GsTexturePackRect &outer, const GsTexturePackRect &inner) {
    return inner.x0 >= outer.x0 && inner.x1 <= outer.x1 && inner.y0 >= outer.y0 &&
           inner.y1 <= outer.y1;
}

uint64_t sizeKey(uint32_t width, uint32_t height) {
    return (static_cast<uint64_t>(width) << 32u) | height;
}

bool isSpaceChar(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\v' || c == '\f';
}

// The white-space separated fields of a line, ignoring anything from a '#' on.
std::vector<std::string_view> fieldsOf(std::string_view line) {
    if (const size_t hash = line.find('#'); hash != std::string_view::npos)
        line = line.substr(0u, hash);
    std::vector<std::string_view> fields;
    size_t i = 0u;
    while (i < line.size()) {
        while (i < line.size() && isSpaceChar(line[i]))
            ++i;
        const size_t start = i;
        while (i < line.size() && !isSpaceChar(line[i]))
            ++i;
        if (i > start)
            fields.push_back(line.substr(start, i - start));
    }
    return fields;
}

// Plain unsigned decimal only: no sign, no spaces, no trailing junk.
bool parseU32(std::string_view token, uint32_t &out) {
    if (token.empty())
        return false;
    uint32_t value = 0u;
    const char *end = token.data() + token.size();
    const auto [ptr, ec] = std::from_chars(token.data(), end, value);
    if (ec != std::errc() || ptr != end)
        return false;
    out = value;
    return true;
}

// Group names become folder names, so they may not hold separators or dots.
bool validGroupName(std::string_view name) {
    if (name.empty())
        return false;
    for (const char c : name) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '_' || c == '-';
        if (!ok)
            return false;
    }
    return true;
}

// The device names Windows reserves: CON, PRN, AUX, NUL, COM1-COM9 and LPT1-LPT9, in
// any case. A folder with one of these names cannot be created there.
bool isReservedWindowsName(std::string_view name) {
    std::string lower;
    for (const char c : name)
        lower.push_back((c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c);
    if (lower == "con" || lower == "prn" || lower == "aux" || lower == "nul")
        return true;
    if (lower.size() != 4u)
        return false;
    const bool comOrLpt = lower.compare(0u, 3u, "com") == 0 || lower.compare(0u, 3u, "lpt") == 0;
    return comOrLpt && lower[3] >= '1' && lower[3] <= '9';
}

struct GridDecl {
    std::string group;
    uint32_t textureWidth = 0u;
    uint32_t textureHeight = 0u;
    uint32_t x = 0u;
    uint32_t y = 0u;
    uint32_t width = 0u;
    uint32_t height = 0u;
    uint32_t cellWidth = 0u;
    uint32_t cellHeight = 0u;
    GsTexturePackFilter filter = GsTexturePackFilter::Linear;
    bool partial = false;
};

// Empty when the ten fields (and the optional eleventh, parcial) describe a valid grid,
// otherwise the reason why not.
std::string checkGridFields(const std::vector<std::string_view> &fields, GridDecl &out) {
    if (!validGroupName(fields[0]))
        return "group name must be letters, digits, '_' or '-'";
    if (isReservedWindowsName(fields[0]))
        return "group name is a reserved Windows device name";
    uint32_t values[8] = {};
    for (size_t i = 0u; i < 8u; ++i) {
        if (!parseU32(fields[1u + i], values[i]))
            return "numbers must be unsigned decimal integers";
    }
    const uint32_t texW = values[0];
    const uint32_t texH = values[1];
    const uint32_t x = values[2];
    const uint32_t y = values[3];
    const uint32_t w = values[4];
    const uint32_t h = values[5];
    const uint32_t cellW = values[6];
    const uint32_t cellH = values[7];

    if (texW == 0u || texH == 0u)
        return "texture size must be positive";
    if (texW > kTexturePackMaxTextureSide || texH > kTexturePackMaxTextureSide)
        return "texture side must be at most 1024 texels";
    if (w == 0u || h == 0u || cellW == 0u || cellH == 0u)
        return "rectangle and cell size must be positive";
    if (w % cellW != 0u || h % cellH != 0u)
        return "cells must divide the rectangle exactly";
    if (static_cast<uint64_t>(x) + w > texW || static_cast<uint64_t>(y) + h > texH)
        return "rectangle lies outside the texture";

    if (fields[9] == "linear")
        out.filter = GsTexturePackFilter::Linear;
    else if (fields[9] == "nearest")
        out.filter = GsTexturePackFilter::Nearest;
    else
        return "filter must be linear or nearest";
    if (fields.size() == 11u && fields[10] != "parcial")
        return "the eleventh field must be parcial";

    out.partial = fields.size() == 11u;
    out.group = std::string(fields[0]);
    out.textureWidth = texW;
    out.textureHeight = texH;
    out.x = x;
    out.y = y;
    out.width = w;
    out.height = h;
    out.cellWidth = cellW;
    out.cellHeight = cellH;
    return {};
}

} // namespace

uint64_t gsTexturePackTileHash(const uint8_t *rgba, uint32_t width, uint32_t height,
                               uint32_t x, uint32_t y) {
    uint64_t acc = kTileSeed;
    if (x < width && y < height) {
        const uint32_t endX = static_cast<uint32_t>(std::min<uint64_t>(uint64_t{x} + kTexturePackTileSize, width));
        const uint32_t endY = static_cast<uint32_t>(std::min<uint64_t>(uint64_t{y} + kTexturePackTileSize, height));
        const size_t rowBytes = static_cast<size_t>(endX - x) * 4u;
        for (uint32_t row = y; row < endY; ++row)
            acc = hashTileBytes(acc, rgba + (static_cast<size_t>(row) * width + x) * 4u, rowBytes);
    }
    return avalanche(acc);
}

uint64_t gsTexturePackRegionKeyFromTiles(uint32_t width, uint32_t height, const uint64_t *tiles) {
    uint64_t key = fnvLittleEndian(kFnvOffset, width, 4u);
    key = fnvLittleEndian(key, height, 4u);
    const uint64_t across = (uint64_t{width} + kTexturePackTileSize - 1u) / kTexturePackTileSize;
    const uint64_t down = (uint64_t{height} + kTexturePackTileSize - 1u) / kTexturePackTileSize;
    for (uint64_t i = 0u; i < across * down; ++i)
        key = fnvLittleEndian(key, tiles[i], 8u);
    return key;
}

uint64_t gsTexturePackRegionKey(const uint8_t *rgba, uint32_t width, uint32_t height) {
    std::vector<uint64_t> tiles;
    for (uint32_t y = 0u; y < height; y += kTexturePackTileSize)
        for (uint32_t x = 0u; x < width; x += kTexturePackTileSize)
            tiles.push_back(gsTexturePackTileHash(rgba, width, height, x, y));
    return gsTexturePackRegionKeyFromTiles(width, height, tiles.data());
}

std::string gsTexturePackKeyName(uint64_t key) {
    char text[17];
    std::snprintf(text, sizeof(text), "%016llx", static_cast<unsigned long long>(key));
    return text;
}

std::filesystem::path gsTexturePackPngPath(const std::filesystem::path &root,
                                           std::string_view group, uint64_t key) {
    return root / std::filesystem::path(std::string(group)) /
           (gsTexturePackKeyName(key) + ".png");
}

std::string gsTexturePackVariantGroup(std::string_view group, GsButtonIcons style) {
    if (group != "mapas")
        return {};
    switch (style) {
    case GsButtonIcons::Xbox:
        return "mapas_xbox";
    case GsButtonIcons::Nintendo:
        return "mapas_nintendo";
    case GsButtonIcons::Original:
        break;
    }
    return {};
}

uint32_t gsTexturePackScale(uint32_t regionWidth, uint32_t regionHeight,
                            uint32_t pngWidth, uint32_t pngHeight) {
    if (regionWidth == 0u || regionHeight == 0u)
        return 0u;
    const uint64_t border = 2u * kTexturePackBorder;
    for (const uint32_t scale : {2u, 4u, 8u}) {
        if (pngWidth == (regionWidth + border) * scale &&
            pngHeight == (regionHeight + border) * scale)
            return scale;
    }
    return 0u;
}

bool gsTexturePackPngSize(const uint8_t *data, size_t size, uint32_t &width, uint32_t &height) {
    // The signature, then the IHDR chunk: its length (13), its type, and the width and
    // height as big-endian 32-bit numbers.
    constexpr size_t kHeaderBytes = 24u;
    constexpr uint8_t kSignature[8] = {0x89u, 'P', 'N', 'G', '\r', '\n', 0x1au, '\n'};
    if (data == nullptr || size < kHeaderBytes || std::memcmp(data, kSignature, sizeof(kSignature)) != 0)
        return false;
    const auto bigEndian32 = [data](size_t at) {
        return (uint32_t{data[at]} << 24u) | (uint32_t{data[at + 1u]} << 16u) |
               (uint32_t{data[at + 2u]} << 8u) | uint32_t{data[at + 3u]};
    };
    if (bigEndian32(8u) != 13u || std::memcmp(data + 12u, "IHDR", 4u) != 0)
        return false;
    const uint32_t w = bigEndian32(16u);
    const uint32_t h = bigEndian32(20u);
    if (w == 0u || h == 0u)
        return false;
    width = w;
    height = h;
    return true;
}

uint8_t gsTexturePackAlphaFromPng(uint8_t alpha) {
    // round(alpha * 0x80 / 255), in integers: floor((alpha * 256 + 255) / 510).
    return static_cast<uint8_t>((256u * alpha + 255u) / 510u);
}

void gsTexturePackAlphaFromPngRgba(uint8_t *rgba, size_t pixelCount) {
    for (size_t i = 0u; i < pixelCount; ++i)
        rgba[i * 4u + 3u] = gsTexturePackAlphaFromPng(rgba[i * 4u + 3u]);
}

void GsTexturePackIndex::clear() {
    m_cells.clear();
    m_bySize.clear();
}

bool GsTexturePackIndex::parse(std::string_view text, std::vector<std::string> &warnings,
                               std::string &error) {
    clear();
    try {
        return parseText(text, warnings, error);
    } catch (const std::bad_alloc &) {
        clear();
        error = "regioes.txt is too large to read";
        return false;
    }
}

bool GsTexturePackIndex::parseText(std::string_view text, std::vector<std::string> &warnings,
                                   std::string &error) {
    constexpr std::string_view kUtf8Bom = "\xEF\xBB\xBF";
    if (text.substr(0u, kUtf8Bom.size()) == kUtf8Bom)
        text.remove_prefix(kUtf8Bom.size());

    bool versionSeen = false;
    uint32_t lineNo = 0u;
    size_t pos = 0u;
    while (pos < text.size()) {
        size_t end = text.find('\n', pos);
        if (end == std::string_view::npos)
            end = text.size();
        const std::string_view line = text.substr(pos, end - pos);
        pos = end + 1u;
        ++lineNo;

        if (lineNo == 1u) {
            const auto fields = fieldsOf(line);
            if (fields.size() != 2u || fields[0] != "version" || fields[1] != "1") {
                clear();
                error = "regioes.txt line 1 must be 'version 1'";
                return false;
            }
            versionSeen = true;
            continue;
        }

        const auto fields = fieldsOf(line);
        if (fields.empty())
            continue;
        const std::string prefix = "regioes.txt line " + std::to_string(lineNo) + ": ";
        if (fields.size() != 10u && fields.size() != 11u) {
            warnings.push_back(prefix + "expected 10 or 11 fields, found " +
                               std::to_string(fields.size()) + "; line ignored");
            continue;
        }
        GridDecl decl;
        if (const std::string reason = checkGridFields(fields, decl); !reason.empty()) {
            warnings.push_back(prefix + reason + "; line ignored");
            continue;
        }

        const uint32_t across = decl.width / decl.cellWidth;
        const uint32_t down = decl.height / decl.cellHeight;
        const uint64_t count = uint64_t{across} * down;
        if (m_cells.size() + count > kTexturePackMaxRegions) {
            warnings.push_back(prefix + "the pack would declare more than " +
                               std::to_string(kTexturePackMaxRegions) + " regions; line ignored");
            continue;
        }
        for (uint32_t row = 0u; row < down; ++row) {
            for (uint32_t col = 0u; col < across; ++col) {
                GsTexturePackCell cell;
                cell.group = decl.group;
                cell.textureWidth = decl.textureWidth;
                cell.textureHeight = decl.textureHeight;
                cell.rect.x0 = decl.x + col * decl.cellWidth;
                cell.rect.y0 = decl.y + row * decl.cellHeight;
                cell.rect.x1 = cell.rect.x0 + decl.cellWidth;
                cell.rect.y1 = cell.rect.y0 + decl.cellHeight;
                cell.filter = decl.filter;
                cell.partial = decl.partial;
                cell.line = lineNo;
                const auto index = static_cast<uint32_t>(m_cells.size());
                m_bySize[sizeKey(decl.textureWidth, decl.textureHeight)].push_back(index);
                m_cells.push_back(std::move(cell));
            }
        }
    }

    if (!versionSeen) {
        clear();
        error = "regioes.txt is empty; it must start with 'version 1'";
        return false;
    }
    return true;
}

bool GsTexturePackIndex::load(const std::filesystem::path &regionsFile,
                              std::vector<std::string> &warnings, std::string &error) {
    clear();
    // No path in the message: path::string() throws for a name the ANSI code page
    // cannot hold, and this function reports failure, it does not throw.
    try {
        std::ifstream file(regionsFile, std::ios::binary);
        if (!file) {
            error = "cannot open regioes.txt";
            return false;
        }
        const std::string text((std::istreambuf_iterator<char>(file)),
                               std::istreambuf_iterator<char>());
        return parse(text, warnings, error);
    } catch (const std::exception &) {
        clear();
        error = "cannot read regioes.txt";
        return false;
    }
}

std::vector<const GsTexturePackCell *> GsTexturePackIndex::candidates(
    uint32_t textureWidth, uint32_t textureHeight, const GsTexturePackRect &rect) const {
    std::vector<const GsTexturePackCell *> out;
    if (rect.empty())
        return out;
    const auto bucket = m_bySize.find(sizeKey(textureWidth, textureHeight));
    if (bucket == m_bySize.end())
        return out;
    for (const uint32_t index : bucket->second) {
        if (contains(m_cells[index].rect, rect))
            out.push_back(&m_cells[index]);
    }
    return out;
}

const GsTexturePackCell *GsTexturePackIndex::find(
    uint32_t textureWidth, uint32_t textureHeight, const GsTexturePackRect &rect,
    const std::function<bool(const GsTexturePackCell &)> &accept) const {
    if (rect.empty())
        return nullptr;
    const auto bucket = m_bySize.find(sizeKey(textureWidth, textureHeight));
    if (bucket == m_bySize.end())
        return nullptr;
    for (const uint32_t index : bucket->second) {
        const GsTexturePackCell &cell = m_cells[index];
        if (!contains(cell.rect, rect))
            continue;
        if (!accept || accept(cell))
            return &cell;
    }
    return nullptr;
}

} // namespace dq8::gfx
