// SPDX-License-Identifier: MIT
#pragma once
#include "AstonCameraAbi.h"
#include <stddef.h>

// Measure the existing packed Y plane. No extra raw capture, full-frame
// conversion or image retention. Four central tiles carry more weight.
typedef struct {
    uint32_t score;
    uint8_t tiles[16];
    uint8_t textured;
} AstonFocusMeasure;

static inline unsigned aston_focus_diff(unsigned a, unsigned b) {
    return a > b ? a - b : b - a;
}

static inline unsigned aston_focus_mean(const uint8_t *p, unsigned stride) {
    return (p[0] + p[1] + p[stride] + p[stride+1] + 2u) >> 2;
}

static inline AstonFocusMeasure aston_focus_measure(const uint8_t *y, unsigned w, unsigned h) {
    AstonFocusMeasure m = {0, {0}, 0};
    if (!y || w < 128 || h < 128 || w > 2048 || h > 1536) return m;
    uint64_t fine = 0, broad = 0;
    unsigned edges = 0, samples = 0;
    for (unsigned i = 0; i < 16; ++i) {
        const unsigned tx = i % 4, ty = i / 4;
        const unsigned weight = (tx == 1 || tx == 2) && (ty == 1 || ty == 2) ? 3u : 1u;
        unsigned sum = 0, n = 0;
        for (unsigned r = (ty+2)*h/8; r < (ty+3)*h/8; r += 8) {
            for (unsigned c = (tx+2)*w/8; c < (tx+3)*w/8; c += 8) {
                const uint8_t *p = y + (size_t)r*w + c;
                const unsigned v = aston_focus_mean(p,w);
                sum += v;
                ++n;
                if (v < 20 || v > 240) continue;
                const unsigned x = aston_focus_diff(v, aston_focus_mean(p+2,w));
                const unsigned z = aston_focus_diff(v, aston_focus_mean(p+2*w,w));
                const unsigned bx = aston_focus_diff(v, aston_focus_mean(p+8,w));
                const unsigned bz = aston_focus_diff(v, aston_focus_mean(p+8*w,w));
                // Ignore small fluctuations in flat areas. Compare squared
                // short and long gradients to reduce exposure dependence.
                if (bx + bz >= 18) ++edges;
                fine += weight * ((x > 5 ? x*x : 0) + (z > 5 ? z*z : 0));
                broad += weight * (bx*bx + bz*bz);
            }
        }
        samples += n;
        m.tiles[i] = (uint8_t)(sum/n);
    }
    m.textured = edges * 160u >= samples && broad > 6u * samples;
    if (m.textured) m.score = (uint32_t)((fine * 4096u) / (broad + 64u*samples));
    return m;
}

static inline unsigned aston_focus_change(const AstonFocusMeasure *a, const AstonFocusMeasure *b) {
    unsigned total = 0;
    for (unsigned i = 0; i < 16; ++i) total += aston_focus_diff(a->tiles[i], b->tiles[i]);
    return total / 16;
}

enum { AstonFocusIdle, AstonFocusCoarse, AstonFocusLeft, AstonFocusRight, AstonFocusReturn };
typedef struct {
    AstonFocusMeasure previous, locked;
    unsigned phase, settled, unstable, cooldown, skip, havePrevious, haveLock;
    unsigned desired, origin, coarse, peak, best, bestScore, scans;
} AstonAutoFocus;

// One bounded move per delivered frame. Do not sleep the CMIO delivery
// thread. Skip the first sample after a move to discard in-flight pixels.
static inline unsigned aston_focus_move(AstonAutoFocus *af, const AstonCamFocus *lens) {
    unsigned here = lens->position, dest = af->desired;
    if (dest == here) return 0;
    if (dest > here + ASTON_FOCUS_MAX_STEP) return here + ASTON_FOCUS_MAX_STEP;
    if (here > dest + ASTON_FOCUS_MAX_STEP) return here - ASTON_FOCUS_MAX_STEP;
    af->skip = 1;
    return dest;
}

static inline unsigned aston_focus_update(AstonAutoFocus *af, const AstonCamFocus *lens,
                                          const AstonFocusMeasure *m) {
    if (lens->error || !lens->farCode || lens->nearCode <= lens->farCode ||
        lens->position < lens->farCode || lens->position > lens->nearCode) return 0;
    const unsigned here = lens->position, lo = lens->farCode, hi = lens->nearCode;
    const unsigned motion = af->havePrevious ? aston_focus_change(m, &af->previous) : 0;
    af->previous = *m;
    af->havePrevious = 1;
    if (af->desired && af->desired != here) return aston_focus_move(af, lens);
    if (af->skip) { --af->skip; return 0; }
    if (af->phase == AstonFocusReturn) {
        af->phase = AstonFocusIdle;
        af->cooldown = 30;
        af->locked = *m;
        af->haveLock = af->unstable < 3 && m->textured && m->score > 0;
        af->unstable = af->settled = 0;
        return 0;
    }
    if (af->phase == AstonFocusIdle) {
        if (af->cooldown) { --af->cooldown; return 0; }
        // Keep focus on a stationary scene, including a blank wall.
        // A persistent loss of detail or a new subject can start a sweep.
        if (!m->textured || motion > 6 || (af->haveLock &&
            aston_focus_change(m, &af->locked) < 13 &&
            (uint64_t)m->score * 3 >= (uint64_t)af->locked.score * 2)) {
            af->settled = 0;
            return 0;
        }
        if (++af->settled < (af->haveLock ? 6u : 3u)) return 0;
        ++af->scans;
        af->phase = AstonFocusCoarse;
        af->origin = af->best = here;
        af->bestScore = m->score;
        af->coarse = 0;
        af->desired = lo;
        if (here != lo) return aston_focus_move(af, lens);
    }
    if (motion > 9 || !m->textured) {
        if (++af->unstable < 3) return 0;
        af->phase = AstonFocusReturn;
        af->desired = af->origin;
        af->haveLock = 0;
        return aston_focus_move(af, lens);
    }
    af->unstable = 0;
    if (m->textured && (uint64_t)m->score * 100 > (uint64_t)af->bestScore * 104) {
        af->bestScore = m->score;
        af->best = here;
    }
    // Seven evenly spaced coarse points. Stop past a convincing peak,
    // then check one third of a step on either side of that peak.
    const unsigned step = (hi-lo+5)/6;
    const unsigned fine = (step+1)/3;
    if (af->phase == AstonFocusCoarse) {
        const int passed = here >= af->best + step && af->bestScore &&
            (uint64_t)m->score * 5 < (uint64_t)af->bestScore * 4;
        if (af->coarse < 6 && !passed) {
            ++af->coarse;
            af->desired = lo + ((hi-lo)*af->coarse+3)/6;
            return aston_focus_move(af,lens);
        }
        af->peak = af->best;
        af->phase = AstonFocusLeft;
        af->desired = af->peak >= lo+fine ? af->peak-fine : lo;
        if (af->desired != here && af->desired != af->peak) return aston_focus_move(af,lens);
    }
    if (af->phase == AstonFocusLeft) {
        af->phase = AstonFocusRight;
        af->desired = af->peak+fine <= hi ? af->peak+fine : hi;
        if (af->desired != here && af->desired != af->peak) return aston_focus_move(af,lens);
    }
    af->phase = AstonFocusReturn;
    af->desired = af->best;
    return aston_focus_move(af,lens);
}
