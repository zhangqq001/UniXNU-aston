/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "AstonX70Edge.h"

/* An edge is never recycled across a remoteproc reset. Only local state is
 * retired on detach. A later owner must obtain fresh SMEM ownership first. */
static int stop(AstonX70Edge *e, int rc)
{
    aston_x70_detach(&e->link);
    e->phase = AstonX70EdgeStopped;
    e->error = rc;
    e->ring = 0;
    e->context = 0;
    e->glink.kick = 0;
    return rc;
}
void aston_x70_edge_stop(AstonX70Edge *e)
{
    if (e && e->phase != AstonX70EdgeStopped && e->phase != AstonX70EdgeNew)
        stop(e, AstonX70Changed);
}
static void kick(void *context)
{
    AstonX70Edge *e = context;
    if (e->ring && (e->phase == AstonX70EdgeStarted || e->phase == AstonX70EdgeLive))
        e->ring(e->context, AstonX70IpccClient, AstonX70GlinkSignal);
}

/* SMEM partition 0:1 has its own instance of each of these IDs. A preexisting
 * inbound item could belong to a live or retired peer. Leave it untouched. */
static int empty(const AstonX70Edge *e)
{
    const uint16_t ids[] = {AstonX70Inbound, AstonX70Outbound, AstonX70Desc, AstonX70Tx, AstonX70Rx};
    uint32_t off, size;
    for (unsigned i = 0; i < sizeof ids / sizeof ids[0]; ++i) {
        int rc = qcom_smem_find(&e->smem, &e->part, ids[i], &off, &size);
        if (rc == QcomSmemOk) return AstonX70Busy;
        if (rc != QcomSmemMissing) return AstonX70Invalid;
    }
    uint32_t low = qcom_smem_read32(&e->smem, e->part.offset + 12);
    uint32_t high = qcom_smem_read32(&e->smem, e->part.offset + 16);
    /* Three 16-byte uncached item headers, data rounded up to eight. */
    uint32_t need = 3 * 16 + ((QCOM_SMP2P_ITEM_BYTES + 7) & ~7u) + AstonX70DescriptorBytes + AstonX70FifoBytes;
    if (low < 32 || (low & 7) || high > e->part.size || high < low || need > high - low) return AstonX70Invalid;
    return AstonX70Ok;
}
static int own(AstonX70Edge *e, uint16_t id, uint32_t size, uint32_t *off)
{
    uint32_t n;
    return qcom_smem_alloc(&e->smem, &e->part, id, size) ||
           qcom_smem_find(&e->smem, &e->part, id, off, &n) || n != size || (*off & 7) ||
           *off > e->smem.size || n > e->smem.size - *off;
}

int aston_x70_edge_prepare(AstonX70Edge *e, const QcomSmem *s, uint8_t *storage, size_t capacity,
                           AstonX70Ring ring, void *context)
{
    if (!e || !s || !s->base || !storage || !ring || capacity < AstonX70IntentBytes * AstonX70Intents)
        return AstonX70Invalid;
    if (e->phase != AstonX70EdgeNew) return AstonX70Busy;
    e->smem = *s;
    if (qcom_smem_partition(&e->smem, QCOM_SMEM_HOST_APPS, AstonX70Peer, &e->part)) return AstonX70Invalid;
    int rc = empty(e);
    if (rc) return rc;
    if (own(e, AstonX70Outbound, QCOM_SMP2P_ITEM_BYTES, &e->out_offset) ||
        own(e, AstonX70Desc, AstonX70DescriptorBytes, &e->desc_offset) ||
        own(e, AstonX70Tx, AstonX70FifoBytes, &e->tx_offset)) return stop(e, AstonX70Transport);
    volatile uint32_t *smp = (volatile uint32_t *)(s->base + e->out_offset);
    qcom_smp2p_init_out(&e->smp, smp, QCOM_SMEM_HOST_APPS, AstonX70Peer);
    if (qcom_smp2p_add_entry(&e->smp, "master-kernel") != 0 ||
        qcom_smp2p_add_entry(&e->smp, "ipa") != 1) return stop(e, AstonX70Transport);
    /* qcom_glink_smem descriptor layout. Apps owns TX head and RX tail.
     * The peer publishes FIFO 1 after boot, possibly much later than SMP2P. */
    volatile uint32_t *d = (volatile uint32_t *)(s->base + e->desc_offset);
    QcomGlinkFifo tx = {d + 1, d, s->base + e->tx_offset, AstonX70FifoBytes};
    QcomGlinkFifo rx = {d + 3, d + 2, 0, 0};
    qcom_glink_init(&e->glink, tx, rx, kick, e);
    rc = aston_x70_attach(&e->link, &e->glink, storage, capacity);
    if (rc) return stop(e, rc);
    e->ring = ring;
    e->context = context;
    e->phase = AstonX70EdgePrepared;
    return AstonX70Ok;
}

int aston_x70_edge_start(AstonX70Edge *e, uint64_t now_ms)
{
    if (!e || e->phase != AstonX70EdgePrepared) return AstonX70Invalid;
    e->start_ms = e->last_ms = now_ms;
    e->phase = AstonX70EdgeStarted;
    e->ring(e->context, AstonX70IpccClient, AstonX70Smp2pSignal);
    return AstonX70Ok;
}

static int peer_item(AstonX70Edge *e, uint16_t item, uint32_t *off, uint32_t *size)
{
    int rc = qcom_smem_find(&e->smem, &e->part, item, off, size);
    if (rc == QcomSmemMissing) return AstonX70Waiting;
    if (rc || (*off & 3) || *off < e->part.offset + 32 || *off > e->part.offset + e->part.size ||
        *size > e->part.offset + e->part.size - *off) return AstonX70Invalid;
    return AstonX70Ok;
}

static int observe(AstonX70Edge *e)
{
    uint32_t at, n;
    int rc = peer_item(e, AstonX70Inbound, &at, &n);
    if (rc == AstonX70Waiting) return e->in_offset ? AstonX70Changed : AstonX70Waiting;
    if (rc || n < QCOM_SMP2P_ITEM_BYTES || (e->in_offset && e->in_offset != at)) return AstonX70Invalid;
    volatile uint32_t *in = (volatile uint32_t *)(e->smem.base + at);
    if (qcom_smp2p_check_in(in, QCOM_SMEM_HOST_APPS, AstonX70Peer))
        return e->in_offset ? AstonX70Changed : AstonX70Waiting;
    uint32_t flags = in[4] & QCOM_SMP2P_FLAG_RESTART_DONE;
    if (e->in_offset && e->incoming_flags != flags) return AstonX70Changed;
    e->in_offset = at;
    e->smp.in = in;
    e->incoming_flags = flags;
    int index = qcom_smp2p_find_in(&e->smp, "slave-kernel");
    if (index < 0) return e->ready_seen ? AstonX70Changed : AstonX70Waiting;
    e->slave = qcom_smp2p_in_value(&e->smp, index);
    if (e->slave & AstonX70Fatal) return AstonX70Transport;
    uint32_t changed = 0;
    if (qcom_smp2p_service(&e->smp, "slave-kernel", &e->slave, &changed))
        e->ring(e->context, AstonX70IpccClient, AstonX70Smp2pSignal);
    if (e->slave & AstonX70Fatal) return AstonX70Transport;
    if (e->slave & AstonX70Ready) e->ready_seen = 1;
    if (e->slave & AstonX70Handover) e->handover_seen = 1;
    return e->ready_seen ? AstonX70Ok : AstonX70Waiting;
}

static int valid_indices(const QcomGlinkFifo *f)
{
    uint32_t head = *f->head, tail = *f->tail;
    return head < f->length && tail < f->length && !((head | tail) & 7);
}

int aston_x70_edge_pump(AstonX70Edge *e, uint64_t now_ms)
{
    if (!e || (e->phase != AstonX70EdgeStarted && e->phase != AstonX70EdgeLive)) return AstonX70Invalid;
    if (now_ms < e->last_ms || (e->phase != AstonX70EdgeLive && now_ms - e->start_ms >= 30000))
        return stop(e, AstonX70Timeout);
    e->last_ms = now_ms;
    int rc = observe(e);
    if (rc < 0) return stop(e, rc);
    if (rc == AstonX70Waiting) return rc;
    uint32_t at, n;
    rc = peer_item(e, AstonX70Rx, &at, &n);
    if (rc == AstonX70Waiting && !e->rx_offset) return AstonX70Waiting;
    if (rc || n < 1024 || (n & 7) || (e->rx_offset && (e->rx_offset != at || e->rx_bytes != n)))
        return stop(e, AstonX70Changed);
    if (!e->rx_offset) {
        e->rx_offset = at;
        e->rx_bytes = n;
        qcom_glink_set_rx(&e->glink, e->smem.base + at, n);
    }
    if (!valid_indices(&e->glink.tx) || !valid_indices(&e->glink.rx)) return stop(e, AstonX70Invalid);
    uint32_t resets = e->link.resets;
    rc = aston_x70_pump(&e->link, now_ms);
    if (rc < 0) return stop(e, rc);
    if (resets != e->link.resets) return stop(e, AstonX70Changed);
    if (!rc) e->phase = AstonX70EdgeLive;
    return rc;
}
