// SPDX-License-Identifier: MIT
#pragma once

// Poll twice per second on a live CMIO session. An unknown observation
// cannot establish presence, absence or permission to reopen a sensor.
typedef struct {
    unsigned sawClient, sawView, emptyPolls, awayPolls, paused;
} AstonStreamGuard;

enum { AstonContinue, AstonPause, AstonResume, AstonClose };

static inline int aston_camera_poll(AstonStreamGuard *guard, int clients, int visible) {
    if (clients > 0) guard->sawClient = 1;
    if (visible == 1) guard->sawView = 1;
    if (guard->sawClient && clients == 0) {
        if (++guard->emptyPolls >= 3) return AstonClose;
    } else {
        guard->emptyPolls = 0;
    }
    if (guard->paused) {
        if (visible == 1 && clients > 0) {
            guard->paused = 0;
            guard->awayPolls = 0;
            return AstonResume;
        }
    } else if (guard->sawView && visible == 0) {
        if (++guard->awayPolls >= 4) {
            guard->paused = 1;
            return AstonPause;
        }
    } else {
        guard->awayPolls = 0;
    }
    return AstonContinue;
}
