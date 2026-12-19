/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "AstonX70Link.h"

/* GLINK callbacks run inside poll(). Queue everything until poll returns so
 * flow-control replies never reenter the FIFO parser. No IPCC work in callbacks. */
static int enqueue(void *context, const uint8_t *packet, uint32_t length)
{
    AstonX70Link *l = context;
    if (l->count == AstonX70Queue || length > sizeof l->tx[0].bytes || length < QCOM_QRTR_HEADER) {
        ++l->refused;
        return -1;
    }
    unsigned at = (l->head + l->count) % AstonX70Queue;
    l->tx[at].length = (uint16_t)length;
    l->tx[at].query_txn = packet[4] == QCOM_QRTR_DATA && packet[12] == 0 && packet[13] == 0x40 ?
                          l->control.transaction : 0;
    for (uint32_t i = 0; i < length; ++i) l->tx[at].bytes[i] = packet[i];
    ++l->count;
    return 0;
}

static void down(AstonX70Link *l)
{
    if (l->up) ++l->resets;
    l->head = l->count = l->up = 0;
    aston_x70_close(&l->control);
}

static void state(void *context, QcomGlinkChannel *channel, int up)
{
    AstonX70Link *l = context;
    if (channel != l->channel) return;
    down(l);
    if (up) {
        const uint16_t last = l->control.transaction;
        if (aston_x70_open(&l->control, enqueue, l, 0x4000)) return;
        l->control.transaction = last;
        l->up = 1;
    }
}

static void receive(void *context, QcomGlinkChannel *channel, const uint8_t *data, uint32_t length)
{
    AstonX70Link *l = context;
    if (channel != l->channel || !l->up) return;
    if (aston_x70_feed(&l->control, data, length)) {++l->bad; return;}
    if (data[4] == QCOM_QRTR_BYE) {
        l->head = l->count = 0;
        ++l->resets;
    }
}

int aston_x70_attach(AstonX70Link *l, QcomGlink *glink, uint8_t *storage, size_t capacity)
{
    if (!l || !glink || !storage || capacity < AstonX70IntentBytes * AstonX70Intents || glink->broken)
        return AstonX70Invalid;
    for (unsigned i = 0; i < QCOM_GLINK_MAX_CHANNELS; ++i)
        if (glink->channel[i].used) return AstonX70Busy;
    const QcomGlinkClient client = {state, receive};
    for (size_t i = 0; i < sizeof *l; ++i) ((uint8_t *)l)[i] = 0;
    l->glink = glink;
    l->channel = qcom_glink_channel(glink, "IPCRTR", AstonX70IntentBytes, AstonX70Intents, storage, &client, l, 0);
    if (!l->channel) {l->glink = 0; return AstonX70Transport;}
    return AstonX70Ok;
}

int aston_x70_pump(AstonX70Link *l, uint64_t now_ms)
{
    if (!l || !l->channel || !l->glink) return AstonX70Invalid;
    /* Expire before receiving, including after sleep or a long gap between events. */
    aston_x70_poll(&l->control, now_ms);
    if (qcom_glink_poll(l->glink) < 0 || l->glink->broken) {down(l); return AstonX70Transport;}
    if (!l->up) return AstonX70Waiting;
    while (l->count) {
        const uint16_t txn = l->tx[l->head].query_txn;
        if (!txn || (l->control.pending && txn == l->control.transaction)) {
            int rc = qcom_glink_send(l->glink, l->channel, l->tx[l->head].bytes, l->tx[l->head].length);
            if (rc == QcomGlinkAgain) return AstonX70Waiting;
            if (rc) {down(l); return AstonX70Transport;}
            ++l->sent;
        }
        l->head = (l->head + 1) % AstonX70Queue;
        --l->count;
    }
    return l->control.router.hello_received ? AstonX70Ok : AstonX70Waiting;
}

/* The owner stops polling this dedicated GLINK before detach and initializes a
 * fresh instance on remoteproc restart. Never touch the remote's shared indices. */
void aston_x70_detach(AstonX70Link *l)
{
    if (!l) return;
    down(l);
    if (l->channel) {
        l->channel->client = (QcomGlinkClient){0};
        l->channel->context = 0;
        l->channel->storage = 0;
        l->channel->used = 0;
    }
    l->channel = 0;
    l->glink = 0;
}
