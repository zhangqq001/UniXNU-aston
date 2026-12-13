// SPDX-License-Identifier: MIT
#pragma once
#include <stddef.h>

// The provider uses quarter-resolution previews. Each interleaved UV pair
// covers a 2x2 luma tile. Both rows carry width bytes before padding.
typedef struct {
    size_t row, uvOffset, bytes;
} AstonNV12Layout;

static inline int aston_nv12_layout(size_t w, size_t h, AstonNV12Layout *layout) {
    if (!layout || !w || !h || ((w | h) & 1) || w > 1024 || h > 768) return 0;
    const size_t pageMask = 16383;
    layout->row = (w + 127) & ~(size_t)127;
    layout->uvOffset = (layout->row * h + pageMask) & ~pageMask;
    layout->bytes = layout->uvOffset + ((layout->row * (h / 2) + pageMask) & ~pageMask);
    return 1;
}
