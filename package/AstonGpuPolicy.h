// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

// The pinned Adreno ABI has two submit methods. Fence waits, allocation
// and queries are not work submissions.
static inline uint32_t aston_gpu_submits(const volatile uint32_t (*methods)[4]) {
    return methods ? methods[5][0] + methods[19][0] : 0;
}

struct AstonFrameWindow {
    uint32_t previous = 0;
    unsigned recent = 0;
    bool sample(uint32_t count) {
        recent = ((recent << 1) | (count != previous)) & 15u;
        previous = count;
        return (recent & (recent-1)) != 0;
    }
};

// Lift the minimum vote only while the display keeps receiving frames
// following a gesture. A sparse update, video left running or background
// compute cannot extend the interaction window.
struct AstonScrollBoost {
    AstonFrameWindow frames;
    uint64_t until = 0, lastFrame = 0;
    bool sample(uint64_t now, uint32_t count, bool touched, uint64_t window, uint64_t gap) {
        if (touched) until = now + window;
        if (count != frames.previous) lastFrame = now;
        const bool sustained = frames.sample(count);
        return window && now < until && sustained && now-lastFrame < gap;
    }
};

// Exclude pauses above 100 ms from the cadence buckets. They can also
// represent a static screen. Counts refer to completed display transfers.
static inline unsigned aston_frame_bucket(uint64_t usec) {
    return usec < 25000 ? 0u : usec < 42000 ? 1u : usec <= 100000 ? 2u : 3u;
}
