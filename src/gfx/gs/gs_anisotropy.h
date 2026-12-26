// Decides which draws are candidates for the anisotropic texture filter.
//
// Pure predicate over a GSDrawState: no device and no backend state, so it is
// tested directly in gs_2d_tests.cpp. It is header-only so the backend can call
// it without another translation unit.
#pragma once

#include "gfx/gs/gs_state.h"
#include "runtime/gs/gs_types.h"

#include <cstdint>

namespace dq8::gfx {

// True when a draw may be filtered anisotropically. Every condition must hold:
//   - texture mapping is on (PRIM.TME);
//   - the primitive is TRIANGLE, TRISTRIP or TRIFAN;
//   - the coordinates are STQ, not ST (PRIM.FST off);
//   - the texture is sampled with linear filtering (linearFilter);
//   - the texture PSM is indexed: T8, T4, T8H, T4HL or T4HH;
//   - the depth test is on (TEST.ZTE) and ZTST is not ALWAYS;
//   - the frame buffer is CT32 or CT24.
inline bool gsIsAnisotropicCandidate(const GSDrawState &state) {
    if (!state.prim.tme || state.prim.fst || !state.linearFilter)
        return false;
    if (state.prim.type != GS_PRIM_TRIANGLE &&
        state.prim.type != GS_PRIM_TRISTRIP &&
        state.prim.type != GS_PRIM_TRIFAN)
        return false;

    // Masked the same way as gsIsIndexedPsm and gsIsColorFramePsm (gs_vram.cpp).
    switch (state.context.tex0.psm & 0x3fu) {
    case GS_PSM_T8:
    case GS_PSM_T4:
    case GS_PSM_T8H:
    case GS_PSM_T4HL:
    case GS_PSM_T4HH:
        break;
    default:
        return false;
    }
    switch (state.context.frame.psm & 0x3fu) {
    case GS_PSM_CT32:
    case GS_PSM_CT24:
        break;
    default:
        return false;
    }

    // Same TEST layout as gsDecodeTest (gs_state.cpp): ZTE is bit 16 and ZTST
    // is bits 17..18. Kept inline so this header needs no translation unit.
    const uint64_t test = state.context.test;
    const bool depthTestEnabled = ((test >> 16u) & 0x1ull) != 0ull;
    const auto depthTest = static_cast<GsDepthTest>((test >> 17u) & 0x3ull);
    return depthTestEnabled && depthTest != kDepthAlways;
}

}  // namespace dq8::gfx
