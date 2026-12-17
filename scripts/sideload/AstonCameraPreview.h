// SPDX-License-Identifier: MIT
#pragma once
#include "AstonCameraColor.h"
#include "AstonCameraSurface.h"
#include "AstonCameraExposure.h"

typedef struct {
    uint8_t r[1024], g[1024], b[1024];
} AstonPreviewLUT;

typedef struct {
    unsigned red, blue, digital; // Q10
} AstonPreviewGains;

static inline unsigned aston_gain(unsigned value, unsigned low, unsigned high) {
    return value < low ? low : value > high ? high : value;
}

// Meter the center three quarters of the frame. Read just one 2x2 cell
// in each 32x32 region instead of staging an entire linear RGB frame.
static inline unsigned aston_preview_lut(const uint8_t *raw, const AstonCamStartReq *req,
                                         const uint8_t *srgb, AstonPreviewGains *gains,
                                         AstonPreviewLUT *lut) {
    unsigned red = 0, green = 0, blue = 0, count = 0;
    unsigned bayer = aston_camera_bayer(req->mode);
    for (unsigned y = (req->height / 8) & ~1u; y + 1 < req->height * 7 / 8; y += 32) {
        const uint8_t *a = raw + (size_t)y * req->stride;
        const uint8_t *b = a + req->stride;
        for (unsigned x = (req->width / 8) & ~1u; x + 1 < req->width * 7 / 8; x += 32) {
            AstonCameraRGB px = aston_camera_rgb(bayer, aston_raw10_pixel(a, x), aston_raw10_pixel(a, x + 1),
                                                 aston_raw10_pixel(b, x), aston_raw10_pixel(b, x + 1));
            red += aston_camera_linear(px.r);
            green += aston_camera_linear(px.g);
            blue += aston_camera_linear(px.b);
            ++count;
        }
    }
    if (!count) return 0;
    red /= count; green /= count; blue /= count;
    unsigned r = red > 3 ? aston_gain(1024u * green / red, 512, 2560) : 1024;
    unsigned b = blue > 3 ? aston_gain(1024u * green / blue, 512, 2560) : 1024;
    unsigned d = req->mode == ASTON_CAM_MODE_S5K3P9 ?
        aston_gain(1024u * 128u / (green ? green : 1u), 1024, 3072) : 1024;
    // Suppress changes in white balance from a single moving subject.
    gains->red = gains->red ? (3u * gains->red + r) / 4u : r;
    gains->blue = gains->blue ? (3u * gains->blue + b) / 4u : b;
    gains->digital = d;
    for (unsigned i = 0; i < 1024; ++i) {
        unsigned v = (aston_camera_linear(i) * d * 1023u + 491008u) / (959u * 1024u);
        lut->r[i] = srgb[aston_gain((v * gains->red + 512u) >> 10, 0, 1023)];
        lut->g[i] = srgb[aston_gain(v, 0, 1023)];
        lut->b[i] = srgb[aston_gain((v * gains->blue + 512u) >> 10, 0, 1023)];
    }
    return green;
}

static inline uint8_t aston_clip8(int v) {
    return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
}

// Each packed group spans four adjacent Bayer sites. Each pair of
// groups yields two neighboring RGB samples from distinct Bayer cells.
static inline AstonCameraRGB aston_preview_cell(const uint8_t *a, const uint8_t *b, unsigned x,
                                                unsigned order, const AstonPreviewLUT *lut) {
    AstonCameraRGB p = aston_camera_rgb(order, aston_raw10_pixel(a, x), aston_raw10_pixel(a, x + 1),
                                      aston_raw10_pixel(b, x), aston_raw10_pixel(b, x + 1));
    AstonCameraRGB out = {lut->r[p.r], lut->g[p.g], lut->b[p.b]};
    return out;
}

static inline uint8_t aston_preview_y(AstonCameraRGB p, int video) {
    return video ? (uint8_t)(((66 * p.r + 129 * p.g + 25 * p.b + 128) >> 8) + 16)
                 : (uint8_t)((77 * p.r + 150 * p.g + 29 * p.b + 128) >> 8);
}

// The caller validates the complete buffers, then distributes disjoint
// output row pairs. The front sensor rotates by 180 degrees without
// swapping the interleaved Cb and Cr bytes.
static inline void aston_preview_rows(const uint8_t *raw, const AstonCamStartReq *req,
                                      const AstonPreviewLUT *lut, int video, uint8_t *dst,
                                      unsigned firstPair, unsigned endPair) {
    unsigned w = req->width / 2u, h = req->height / 2u;
    unsigned bayer = aston_camera_bayer(req->mode);
    int front = req->mode == ASTON_CAM_MODE_S5K3P9;
    for (unsigned pair = firstPair; pair < endPair; ++pair) {
        unsigned y = front ? h - 2u - pair * 2u : pair * 2u;
        uint8_t *y0 = dst + (size_t)y * w;
        uint8_t *y1 = y0 + w;
        uint8_t *uv = dst + (size_t)w * h + (size_t)(y / 2) * w;
        const uint8_t *a = raw + (size_t)pair * 4u * req->stride;
        const uint8_t *b = a + req->stride, *c = b + req->stride, *d = c + req->stride;
        for (unsigned x = 0; x < w; x += 2) {
            const unsigned j = front ? w - 2u - x : x;
            AstonCameraRGB p = aston_preview_cell(a, b, 2*x, bayer, lut);
            AstonCameraRGB q = aston_preview_cell(a, b, 2*x+2, bayer, lut);
            AstonCameraRGB s = aston_preview_cell(c, d, 2*x, bayer, lut);
            AstonCameraRGB t = aston_preview_cell(c, d, 2*x+2, bayer, lut);
            y0[j]   = aston_preview_y(front ? t : p, video);
            y0[j+1] = aston_preview_y(front ? s : q, video);
            y1[j]   = aston_preview_y(front ? q : s, video);
            y1[j+1] = aston_preview_y(front ? p : t, video);
            int r = (int)((p.r + q.r + s.r + t.r + 2) >> 2);
            int g = (int)((p.g + q.g + s.g + t.g + 2) >> 2);
            int bl = (int)((p.b + q.b + s.b + t.b + 2) >> 2);
            if (video) {
                uv[j]   = aston_clip8(((-38*r - 74*g + 112*bl + 128) >> 8) + 128);
                uv[j+1] = aston_clip8(((112*r - 94*g - 18*bl + 128) >> 8) + 128);
            } else {
                uv[j]   = aston_clip8(((-43*r - 85*g + 128*bl + 128) >> 8) + 128);
                uv[j+1] = aston_clip8(((128*r - 107*g - 21*bl + 128) >> 8) + 128);
            }
        }
    }
}
