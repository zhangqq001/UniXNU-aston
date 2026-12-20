/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "AstonX70Link.h"
#include "ShengQrtrDomains.h"

static uint32_t word(const uint8_t *p)
{
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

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
    int request = l->control.pending && length >= QCOM_QRTR_HEADER + QCOM_QMI_HEADER &&
                  word(packet + 4) == QCOM_QRTR_DATA && word(packet + 12) == l->control.client_port &&
                  packet[QCOM_QRTR_HEADER] == QCOM_QMI_REQUEST;
    l->tx[at].query_txn = request ? l->control.transaction : 0;
    for (uint32_t i = 0; i < length; ++i) l->tx[at].bytes[i] = packet[i];
    ++l->count;
    return 0;
}

static void down(AstonX70Link *l)
{
    if (l->up) ++l->resets;
    if (l->rmtfs) {
        aston_x70_rmtfs_reset(l->rmtfs, 0);
        l->rmtfs->router = 0;
    }
    l->head = l->count = l->up = 0;
    l->scan = (AstonX70Scan){.result = AstonX70Changed};
    aston_x70_close(&l->control);
}

/* Answer only service discovery for a peer on this IPCRTR link. No local
 * service or client registration is shared with the audio DSP instance. */
static void locator(void *context, QcomQrtr *q, uint32_t port, uint32_t node, uint32_t from,
                    const uint8_t *data, uint32_t length)
{
    AstonX70Link *l = context;
    if (node != AstonX70ModemNode || port != AstonX70LocatorPort || q != &l->control.router) return;
    ++l->locator_received;
    QcomQmiMessage request;
    if (qcom_qmi_parse(data, length, &request) || request.length != length - QCOM_QMI_HEADER ||
        request.type != QCOM_QMI_REQUEST || request.message != QCOM_SERVLOC_GET_DOMAIN_LIST) return;
    unsigned seen = 0;
    for (uint32_t at = 0; at < request.length;) {
        if (request.length - at < 3) return;
        const uint8_t *v = request.tlvs + at;
        uint32_t n = v[1] | (uint32_t)v[2] << 8;
        if (n > request.length - at - 3) return;
        if (v[0] == 1 && n && n <= 64 && !(seen & 1)) seen |= 1;
        else if (v[0] == 16 && n == 4 && !(seen & 2)) seen |= 2;
        else return;
        at += 3 + n;
    }
    if (!(seen & 1)) return;
    uint8_t answer[480];
    uint32_t n = sheng_domain_list(data, length, answer, sizeof answer);
    if (n && !qcom_qrtr_send_data(q, port, node, from, answer, n)) ++l->locator_answered;
}

static int fifo_conflict(const QcomGlink *g, AstonX70Rmtfs *fs, const AstonX70RmtfsRam *ram)
{
    const QcomGlinkFifo *fifo[] = {&g->tx, &g->rx};
    for (unsigned i = 0; i < 2; ++i) {
        const QcomGlinkFifo *f = fifo[i];
        if (!f->data && !f->length) continue;
        if (aston_x70_rmtfs_check(fs, ram, (AstonX70RmtfsSpan){(uint8_t *)(uintptr_t)f->data, f->length}))
            return 1;
    }
    return 0;
}

static void state(void *context, QcomGlinkChannel *channel, int up)
{
    AstonX70Link *l = context;
    if (channel != l->channel) return;
    down(l);
    if (up) {
        const uint16_t last = l->control.transaction;
        if (aston_x70_open(&l->control, enqueue, l, AstonX70ClientPort) ||
            qcom_qrtr_add_service(&l->control.router, QCOM_SERVLOC_SERVICE, QCOM_SERVLOC_INSTANCE,
                                  AstonX70LocatorPort, locator, l) ||
            (l->rmtfs && (fifo_conflict(l->glink, l->rmtfs, &l->ram) ||
                          aston_x70_rmtfs_bind(l->rmtfs, &l->control.router, &l->ram)))) {down(l); return;}
        l->control.transaction = last;
        l->up = 1;
    }
}

static void receive(void *context, QcomGlinkChannel *channel, const uint8_t *data, uint32_t length)
{
    AstonX70Link *l = context;
    if (channel != l->channel || !l->up) return;
    QcomQrtrFrame f = {0};
    if (l->rmtfs && !qcom_qrtr_decode(data, length, 1, &f) && f.type == QCOM_QRTR_DATA &&
        f.dst_port == AstonX70RmtfsPort && l->count + 1u + !!f.confirm > AstonX70Queue) {
        ++l->refused;
        return; /* No transfer if the reply and requested credit cannot be queued. */
    }
    if (aston_x70_feed(&l->control, data, length)) {++l->bad; return;}
    if (l->rmtfs && f.type == QCOM_QRTR_DEL_CLIENT && f.size == 20 && word(f.data + 4) == AstonX70ModemNode) {
        uint32_t client = word(f.data + 8);
        if (client && client < QCOM_QRTR_PORT_CTRL) {
            aston_x70_rmtfs_reset(l->rmtfs, client);
            for (unsigned i = 0; i < l->count; ++i) {
                unsigned at = (l->head + i) % AstonX70Queue;
                const uint8_t *p = l->tx[at].bytes;
                if (word(p + 12) == AstonX70RmtfsPort && word(p + 28) == client) l->tx[at].length = 0;
            }
        }
    }
    if (!l->control.router.hello_received) {
        if (l->rmtfs) aston_x70_rmtfs_reset(l->rmtfs, 0);
        l->head = l->count = 0;
        l->scan = (AstonX70Scan){.result = AstonX70Changed};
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

int aston_x70_serve_ram(AstonX70Link *l, AstonX70Rmtfs *fs, const AstonX70RmtfsRam *ram)
{
    if (!l || !l->channel || !l->glink || !fs || !ram) return AstonX70Invalid;
    if (l->up || l->rmtfs) return AstonX70Busy;
    if (fifo_conflict(l->glink, fs, ram) ||
        aston_x70_rmtfs_check(fs, ram, (AstonX70RmtfsSpan){(uint8_t *)l, sizeof *l}) ||
        aston_x70_rmtfs_check(fs, ram, (AstonX70RmtfsSpan){(uint8_t *)l->glink, sizeof *l->glink}) ||
        aston_x70_rmtfs_check(fs, ram, (AstonX70RmtfsSpan){l->channel->storage, AstonX70Intents * AstonX70IntentBytes}))
        return AstonX70Invalid;
    l->ram = *ram;
    *fs = (AstonX70Rmtfs){0};
    l->rmtfs = fs;
    return AstonX70Ok;
}

static int scan_end(AstonX70Link *l, int result)
{
    l->scan.active = 0;
    l->scan.result = result;
    l->scan.transaction = 0;
    return result;
}

static int scan_step(AstonX70Link *l, uint64_t now_ms)
{
    AstonX70Scan *s = &l->scan;
    AstonX70Control *c = &l->control;
    if (!s->active) return s->result;
    if (!l->up || !c->router.hello_received) return scan_end(l, AstonX70Changed);
    if ((c->status.valid & ((1u << s->next) - 1u)) != ((1u << s->next) - 1u)) {
        if (s->transaction && s->transaction == c->transaction) c->pending = 0;
        return scan_end(l, AstonX70Changed);
    }
    if (s->transaction) {
        if (s->transaction != c->transaction) return scan_end(l, AstonX70Changed);
        if (c->pending) return AstonX70Waiting;
        if (c->result) return scan_end(l, c->result);
        if (!(c->status.valid & (1u << s->next))) return scan_end(l, AstonX70Changed);
        s->transaction = 0;
        ++s->next;
        if (s->next == AstonX70BasicCount ||
            (s->next == AstonX70Registration && c->status.card_state[0] != 1 && c->status.card_state[1] != 1))
            return scan_end(l, AstonX70Ok);
    }
    int rc = aston_x70_query(c, s->next, now_ms);
    if (rc == AstonX70NoEndpoint) return AstonX70Waiting;
    if (rc != AstonX70Waiting) return scan_end(l, rc);
    s->transaction = c->transaction;
    return AstonX70Waiting;
}

int aston_x70_sample(AstonX70Link *l, uint64_t now_ms)
{
    if (!l || !l->glink || !l->channel) return AstonX70Invalid;
    if (!l->up || !l->control.router.hello_received) return AstonX70NoEndpoint;
    if (l->scan.active || l->control.pending) return AstonX70Busy;
    l->scan = (AstonX70Scan){.started_ms = now_ms, .last_ms = now_ms, .active = 1, .result = AstonX70Waiting};
    l->control.status = (AstonX70Status){.mode = AstonX70ModeUnknown};
    l->control.protocol_error = 0;
    return scan_step(l, now_ms);
}

int aston_x70_pump(AstonX70Link *l, uint64_t now_ms)
{
    if (!l || !l->channel || !l->glink) return AstonX70Invalid;
    /* Expire before receiving, including after sleep or a long gap between events. */
    if (l->scan.active && (now_ms < l->scan.last_ms || now_ms - l->scan.started_ms >= 12000)) {
        if (l->control.pending && l->scan.transaction == l->control.transaction) {
            l->control.pending = 0;
            l->control.result = AstonX70Timeout;
        }
        scan_end(l, AstonX70Timeout);
    }
    if (l->scan.active) l->scan.last_ms = now_ms;
    aston_x70_poll(&l->control, now_ms);
    if (qcom_glink_poll(l->glink) < 0 || l->glink->broken) {down(l); return AstonX70Transport;}
    if (!l->up) return AstonX70Waiting;
    if (l->scan.active) scan_step(l, now_ms);
    while (l->count) {
        const uint16_t txn = l->tx[l->head].query_txn;
        if (l->tx[l->head].length && (!txn || (l->control.pending && txn == l->control.transaction))) {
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
    l->rmtfs = 0;
    l->ram = (AstonX70RmtfsRam){0};
}
