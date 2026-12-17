// SPDX-License-Identifier: MIT
#pragma once
#include <stddef.h>
#include "AstonCameraAbi.h"

// Camera2 static metadata on PJE110. The front sensor is mounted at 270
// degrees, opposite both 90 degree rear sensors. AVFoundation does mirroring.
static inline unsigned aston_camera_bayer(unsigned mode) {
    switch (mode) {
    case ASTON_CAM_MODE_IMX890: return 3; // BGGR
    case ASTON_CAM_MODE_S5K3P9: return 2; // GBRG
    default: return 0; // IMX355 and test pattern, RGGB
    }
}

static inline size_t aston_camera_pixel_index(unsigned mode, size_t i, size_t count) {
    return mode == ASTON_CAM_MODE_S5K3P9 && i < count ? count - 1 - i : i;
}

static inline uint16_t aston_camera_linear(uint16_t v) {
    return v > 64 ? (uint16_t)(v - 64) : 0;
}

static inline uint16_t aston_raw10_pixel(const uint8_t *row, uint32_t x) {
    unsigned group = (x >> 2) * 5u;
    unsigned sub = x & 3u;
    return (uint16_t)((row[group + sub] << 2) | ((row[group + 4u] >> (sub * 2u)) & 3u));
}

typedef struct { unsigned r, g, b; } AstonCameraRGB;

static inline AstonCameraRGB aston_camera_rgb(unsigned bayer, unsigned c00, unsigned c01,
                                              unsigned c10, unsigned c11) {
    AstonCameraRGB color;
    switch (bayer & 3u) {
    case 0: color.r = c00; color.g = (c01 + c10) / 2; color.b = c11; break; // RGGB
    case 1: color.r = c01; color.g = (c00 + c11) / 2; color.b = c10; break; // GRBG
    case 2: color.r = c10; color.g = (c00 + c11) / 2; color.b = c01; break; // GBRG
    default: color.r = c11; color.g = (c01 + c10) / 2; color.b = c00; break; // BGGR
    }
    return color;
}
