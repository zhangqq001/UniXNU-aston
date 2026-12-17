// SPDX-License-Identifier: MIT
#pragma once
#include <stddef.h>
#include "AstonCameraAbi.h"

// Use each 2x2 Bayer cell once. The daemon and CMIO must agree on the
// exact byte count even when the destination IOSurface pads its rows.
static inline int aston_preview_size(unsigned mode, size_t *width, size_t *height) {
    AstonCamStartReq raw;
    if (!width || !height || !mode || !aston_cam_layout(mode, &raw)) return 0;
    *width = raw.width / 2u;
    *height = raw.height / 2u;
    return 1;
}

// Each interleaved UV pair covers a 2x2 luma tile. Both planes use width bytes per row before padding.
typedef struct {
    size_t row, uvOffset, bytes;
} AstonNV12Layout;

static inline int aston_nv12_layout(size_t w, size_t h, AstonNV12Layout *layout) {
    if (!layout || !w || !h || ((w | h) & 1) || w > 2048 || h > 1536) return 0;
    const size_t pageMask = 16383;
    layout->row = (w + 127) & ~(size_t)127;
    layout->uvOffset = (layout->row * h + pageMask) & ~pageMask;
    layout->bytes = layout->uvOffset + ((layout->row * (h / 2) + pageMask) & ~pageMask);
    return 1;
}
