// SPDX-License-Identifier: BSD-2-Clause-Patent
// Android A only. Native AF_QIPCRTR client for testing the same three read-only
// messages used in AstonX70Control. No raw packet, SIM or cell identifiers in output.
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <linux/qrtr.h>
#include <time.h>
#include <unistd.h>
#include "../AstonX70Control.h"

#if __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error This test requires a little-endian host
#endif
#ifndef AF_QIPCRTR
#define AF_QIPCRTR 42
#endif

static int64_t millis(void)
{
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t)) return -1;
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static int get_packet(int fd, uint8_t *data, size_t capacity, struct sockaddr_qrtr *src, int64_t deadline)
{
    for (;;) {
        int64_t now = millis();
        if (now < 0 || now >= deadline) return AstonX70Timeout;
        struct pollfd p = {.fd = fd, .events = POLLIN};
        int rc = poll(&p, 1, (int)(deadline - now));
        if (rc < 0 && errno == EINTR) continue;
        if (!rc) return AstonX70Timeout;
        if (rc < 0 || !(p.revents & POLLIN)) return AstonX70Transport;
        socklen_t len = sizeof *src;
        ssize_t n = recvfrom(fd, data, capacity, MSG_TRUNC, (struct sockaddr *)src, &len);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 || (size_t)n > capacity || len != sizeof *src || src->sq_family != AF_QIPCRTR)
            return AstonX70Transport;
        return (int)n;
    }
}

static int lookup(int fd, uint32_t service, struct sockaddr_qrtr *endpoint)
{
    struct sockaddr_qrtr local = {0}, src = {0};
    socklen_t sz = sizeof local;
    if (getsockname(fd, (struct sockaddr *)&local, &sz) || sz != sizeof local ||
        local.sq_node != AstonX70AppsNode) return AstonX70Transport;
    local.sq_port = QRTR_PORT_CTRL;
    struct qrtr_ctrl_pkt request = {.cmd = QRTR_TYPE_NEW_LOOKUP};
    request.server.service = service;
    if (sendto(fd, &request, sizeof request, 0, (struct sockaddr *)&local, sz) != sizeof request)
        return AstonX70Transport;
    int64_t deadline = millis() + 2000;
    for (;;) {
        struct qrtr_ctrl_pkt reply;
        int n = get_packet(fd, (uint8_t *)&reply, sizeof reply, &src, deadline);
        if (n < 0) return n;
        if ((size_t)n != sizeof reply || src.sq_port != QRTR_PORT_CTRL || src.sq_node != local.sq_node ||
            reply.cmd != QRTR_TYPE_NEW_SERVER) continue;
        if (!reply.server.service && !reply.server.instance && !reply.server.node && !reply.server.port)
            return endpoint->sq_port ? 0 : AstonX70NoEndpoint;
        if (reply.server.service != service || reply.server.instance != 1 ||
            reply.server.node != AstonX70ModemNode || !reply.server.port || reply.server.port >= QRTR_PORT_CTRL) continue;
        if (endpoint->sq_port && endpoint->sq_port != reply.server.port) return AstonX70Changed;
        endpoint->sq_family = AF_QIPCRTR;
        endpoint->sq_node = reply.server.node;
        endpoint->sq_port = reply.server.port;
    }
}

static int read_status(int fd, unsigned query, AstonX70Status *status)
{
    struct sockaddr_qrtr remote = {0}, src = {0};
    const uint16_t txn = (uint16_t)(query + 1);
    uint8_t request[QCOM_QMI_HEADER];
    int rc = aston_x70_request(query, txn, request);
    if (rc) return rc;
    rc = lookup(fd, aston_x70_service(query), &remote);
    if (rc) return rc;
    if (sendto(fd, request, sizeof request, 0, (struct sockaddr *)&remote, sizeof remote) != sizeof request)
        return AstonX70Transport;
    const int64_t deadline = millis() + 3000;
    for (;;) {
        uint8_t reply[17408];
        int n = get_packet(fd, reply, sizeof reply, &src, deadline);
        if (n < 0) return n;
        if (src.sq_port == QRTR_PORT_CTRL) return AstonX70Changed;
        if (src.sq_node != remote.sq_node || src.sq_port != remote.sq_port) continue;
        rc = aston_x70_reply(query, txn, reply, (uint32_t)n, status);
        if (rc != AstonX70Waiting) return rc;
    }
}

int main(void)
{
    AstonX70Status status = {0};
    int result[AstonX70BasicCount];
    for (unsigned i = 0; i < AstonX70BasicCount; ++i) {
        int fd = socket(AF_QIPCRTR, SOCK_DGRAM | SOCK_CLOEXEC, 0);
        if (fd < 0) {printf("socket errno=%d\n", errno); return 2;}
        result[i] = read_status(fd, i, &status);
        close(fd);
    }
    printf("uim=%d nas=%d wds=%d valid=%u slots=%u card1=%u card2=%u registration=%u ps_attach=%u wds_client=%u\n",
           result[0], result[1], result[2], status.valid, status.card_count, status.card_state[0], status.card_state[1],
           status.registration, status.packet_attach, status.packet_status);
    return status.valid == 7 ? 0 : 1;
}
