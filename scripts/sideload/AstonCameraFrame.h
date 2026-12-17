// SPDX-License-Identifier: MIT
#pragma once
#include <stddef.h>
#include <stdint.h>

// Compare a small luma grid inside an existing mapping. The signature never
// leaves the process. Only counts of changes are reported.
static inline uint32_t aston_luma_grid(const uint8_t *base, size_t w, size_t h, size_t stride) {
    if (!base || !w || !h || stride < w || w > 8192 || h > 8192 || stride > SIZE_MAX / h) return 0;
    uint32_t value = 2166136261u;
    for (unsigned y = 1; y < 16; y += 2) {
        const uint8_t *row = base + (h * y / 16) * stride;
        for (unsigned x = 1; x < 16; x += 2)
            value = (value ^ row[w * x / 16]) * 16777619u;
    }
    return value;
}

typedef struct {
    uint32_t surface, seed;
} AstonSurfaceStamp;

enum { AstonStampCapacity = 32 };
typedef struct {
    AstonSurfaceStamp entries[AstonStampCapacity];
    unsigned next;
} AstonSurfaceHistory;

// A recycled id with a new seed is already coherent. Compare against the
// previous use of that id, not the immediately preceding frame in the ring.
static inline AstonSurfaceStamp *aston_surface_slot(AstonSurfaceHistory *history, uint32_t surface) {
    if (!surface) return NULL;
    for (unsigned i = 0; i < AstonStampCapacity; ++i) {
        if (history->entries[i].surface == surface) return &history->entries[i];
    }
    return &history->entries[history->next++ % AstonStampCapacity];
}
