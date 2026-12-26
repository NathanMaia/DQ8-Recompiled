// HD button icons for the SDL GPU backend: the Xbox and Nintendo icons that
// gs_button_icons.h draws over the controller cells of the button atlas, made
// again at the texel density of the sprite that reads them (gsButtonIconsHd).
//
// A set is the eight slot textures of one style at one scale. It is made on the
// first draw that reads an icon cell at that style and scale, and kept while
// both stay. The textures sit in the staged uploads, so the caller flushes
// queued draws before it makes a set, and releases the cache where the HD HUD
// is released.
#pragma once

#include "gfx/backends/sdlgpu/sdlgpu_device.h"
#include "gfx/gs/gs_button_icons.h"

#include <SDL3/SDL_gpu.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace dq8::gfx {

class SdlGpuHdIcons {
public:
    // Sets kept at once: one per style and scale. A full cache is emptied rather than
    // evicted, which the caller flushes first.
    static constexpr std::size_t kMaxSets = 4u;

    // One slot of a set: its rectangle in native atlas texels (without the border) and the
    // texture of its HD image, which starts at native texel (x - 1, y - 1).
    struct Cell {
        uint32_t x = 0u;
        uint32_t y = 0u;
        uint32_t width = 0u;
        uint32_t height = 0u;
        SDL_GPUTexture *texture = nullptr;
    };

    explicit SdlGpuHdIcons(SdlGpuDevice &device);
    ~SdlGpuHdIcons();

    SdlGpuHdIcons(const SdlGpuHdIcons &) = delete;
    SdlGpuHdIcons &operator=(const SdlGpuHdIcons &) = delete;

    // True when the set of `style` at `scale` is made.
    bool built(GsButtonIcons style, uint32_t scale) const;

    // The cell of the set whose slot holds the native texels [x0, x1) x [y0, y1) (ends
    // exclusive), or null when no slot holds them or the set is not made.
    const Cell *find(GsButtonIcons style, uint32_t scale, uint32_t x0, uint32_t y0, uint32_t x1,
                     uint32_t y1) const;

    bool full() const { return m_sets.size() >= kMaxSets; }

    // Records the uploads of the set of `style` at `scale` into `commands`. False with `error`
    // set on failure, and then no cell is kept.
    bool create(SDL_GPUCommandBuffer *commands, GsButtonIcons style, uint32_t scale, std::string &error);

    // Once a creation fails the HD icons are off until release().
    bool failed() const { return m_failed; }
    void markFailed() { m_failed = true; }

    // Frees the textures and the sets. Callers must have flushed any queued draw that
    // samples them, or cancelled the staged commands that made them. Safe to call twice.
    void release();

private:
    struct Set {
        GsButtonIcons style = GsButtonIcons::Original;
        uint32_t scale = 0u;
        std::vector<Cell> cells;
    };

    SdlGpuDevice &m_device;
    std::vector<Set> m_sets;
    bool m_failed = false;
};

} // namespace dq8::gfx
