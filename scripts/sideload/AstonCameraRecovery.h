// SPDX-License-Identifier: MIT
#pragma once

#include <errno.h>
#include <stdint.h>
#include <sys/socket.h>

// AstonCameraService maps only an expired GRAB_FRAME wait to kIOReturnTimeout.
// The iPhone SDK used for the daemon does not always ship IOKit headers.
#define ASTON_CAMERA_GRAB_TIMEOUT 0xe00002d6u

// The provider sends one request, then waits for the whole response. EOF,
// another command or an error means it is unsafe to restart on its behalf.
static inline int aston_camera_peer_waiting(int fd) {
    unsigned char byte;
    ssize_t n;
    do {
        n = recv(fd, &byte, 1, MSG_PEEK | MSG_DONTWAIT);
    } while (n < 0 && errno == EINTR);
    return n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK);
}

// One retry for a stalled stream. Require an entire provider reporting
// interval of successful replies before accepting another recovery attempt.
enum { ASTON_CAMERA_RECOVERY_INTERVAL = 50 };
static inline int aston_camera_can_retry(int fd, int32_t result, unsigned remaining) {
    return (uint32_t)result == ASTON_CAMERA_GRAB_TIMEOUT && !remaining && aston_camera_peer_waiting(fd);
}
