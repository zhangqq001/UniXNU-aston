// SPDX-License-Identifier: MIT
#pragma once
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/time.h>

#define ASTON_PROVIDER_STATUS @"/private/var/run/aston-cmio.json"
#define ASTON_DISCOVERY_STATUS @"/private/var/run/aston-av.json"
// Distinct from the old BGRA request. A mismatched peer closes the
// connection instead of parsing the wrong number of bytes.
#define ASTON_FRAME_FULL_NV12  0x4e
#define ASTON_FRAME_VIDEO_NV12 0x56

static inline struct sockaddr_un aston_pipe_addr(void) {
    struct sockaddr_un addr = {
        .sun_len = sizeof(struct sockaddr_un), .sun_family = AF_UNIX,
        .sun_path = "/private/var/run/aston-camera.sock"
    };
    return addr;
}

static inline void aston_pipe_timeout(int fd) {
    struct timeval timeout = { .tv_sec = 4 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
}
