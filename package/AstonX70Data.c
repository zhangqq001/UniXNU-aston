/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SM8550 RMNET packet format, cross-checked with OnePlusOSS if_rmnet.h and
 * rmnet_map_data.c. The length is big-endian and includes trailing padding,
 * excluding both headers. WDA fields use little-endian QMI instead. */
#include "AstonX70Data.h"

static uint32_t be16(const uint8_t *p)
{
    return (uint32_t)p[0] << 8 | p[1];
}

static unsigned version(const uint8_t *p, uint32_t n)
{
    if (n >= 20 && (p[0] >> 4) == 4) {
        unsigned header = (p[0] & 15u) * 4;
        if (header >= 20 && header <= n && be16(p + 2) == n) return 4;
    } else if (n >= 40 && (p[0] >> 4) == 6 && be16(p + 4) == n - 40) return 6;
    return 0;
}

static int current(const AstonX70Control *c, const AstonX70Route *r)
{
    if (!c || !r) return AstonX70Invalid;
    const QcomQrtrServer *s = aston_x70_endpoint(c, AstonX70Wda);
    if (!s || !(c->status.valid & (1u << AstonX70DataFormat)) ||
        c->source[AstonX70DataFormat].port != s->port) return AstonX70NoEndpoint;
    const AstonX70Format *f = &c->status.format;
    if (f->qos || f->link != 2 || f->ul_protocol != 9 || f->dl_protocol != 9 ||
        !f->dl_packets || !f->ul_packets || !f->dl_bytes || !f->ul_bytes || f->dl_min_pad > 63)
        return AstonX70Unsupported;
    for (unsigned i = 0; i < AstonX70PdpCount; ++i) {
        if (!r[i].active) continue;
        if (r[i].active != 1 || r[i].mux == 255 || r[i].mtu < 20 || r[i].mtu > AstonX70MaxIp)
            return AstonX70Invalid;
        for (unsigned j = 0; j < i; ++j) if (r[j].active && r[i].mux == r[j].mux) return AstonX70Invalid;
    }
    return AstonX70Ok;
}

int aston_x70_split(const AstonX70Control *c, const AstonX70Route routes[AstonX70PdpCount],
                     const uint8_t *data, uint32_t length, AstonX70Batch *out)
{
    if (!out) return AstonX70Invalid;
    out->count = out->unknown = out->commands = 0;
    if (!data || !length) return AstonX70Invalid;
    int rc = current(c, routes);
    if (rc) return rc;
    const AstonX70Format *f = &c->status.format;
    if (length > f->dl_bytes) return AstonX70Full;
    unsigned frames = 0, delivered = 0, commands = 0, unknown = 0;
    for (uint32_t at = 0; at < length;) {
        if (++frames > f->dl_packets || frames > AstonX70MaxBatch) return AstonX70Full;
        if (length - at < 4) return AstonX70Invalid;
        const uint8_t *m = data + at;
        uint32_t n = be16(m + 2), pad = m[0] & 63u;
        if (!n || pad >= n || n > length - at - 4) return AstonX70Invalid;
        if (m[0] & 0x80) {
            if (m[0] & 0x40) return AstonX70Unsupported;
            /* MAP management messages are never forwarded as IP. */
            ++commands;
            at += 4 + n;
            continue;
        }
        if (n + 8 > length - at || pad < f->dl_min_pad || m[1] == 255) return AstonX70Invalid;
        /* Header type 2, no chained header. No hardware packet merging. */
        if (!(m[0] & 0x40) || m[4] != 4 || (m[5] & 0x7f) || m[6] || m[7]) return AstonX70Unsupported;
        const uint8_t *ip = m + 8;
        uint32_t bytes = n - pad;
        unsigned v = version(ip, bytes);
        if (!v || bytes > AstonX70MaxIp) return AstonX70Invalid;
        unsigned i = 0;
        while (i < AstonX70PdpCount && (!routes[i].active || routes[i].mux != m[1])) ++i;
        if (i == AstonX70PdpCount) ++unknown;
        else {
            if (bytes > routes[i].mtu) return AstonX70Invalid;
            out->packets[delivered++] = (AstonX70Packet){ip, (uint16_t)bytes, (uint8_t)i, (uint8_t)v};
        }
        at += 8 + n;
    }
    /* The owner sees no packets until the entire aggregate is consistent. */
    out->count = delivered;
    out->commands = commands;
    out->unknown = unknown;
    return AstonX70Ok;
}

int aston_x70_encode(const AstonX70Control *c, const AstonX70Route routes[AstonX70PdpCount],
                      unsigned pdp, const uint8_t *ip, uint32_t length, uint8_t *frame, uint32_t capacity)
{
    int rc = current(c, routes);
    if (rc) return rc;
    if (!ip || !frame || pdp >= AstonX70PdpCount || !routes[pdp].active ||
        length > routes[pdp].mtu || !version(ip, length)) return AstonX70Invalid;
    if (length + 8 > capacity || length + 8 > c->status.format.ul_bytes) return AstonX70Full;
    /* No uplink padding or checksum request. The IP stack supplies the
     * complete datagram and final checksums. No incomplete GSO segments. */
    __builtin_memmove(frame + 8, ip, length);
    frame[0] = 0x40;
    frame[1] = routes[pdp].mux;
    frame[2] = (uint8_t)(length >> 8);
    frame[3] = (uint8_t)length;
    frame[4] = 4;
    frame[5] = frame[6] = frame[7] = 0;
    return (int)length + 8;
}
