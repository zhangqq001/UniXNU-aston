/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "AstonX70Control.h"

/* QMI service, message and required response TLV. Keep the request set closed.
 * See libqmi data/qmi-service-{uim,nas,wds,dms,wda}.json for the public wire layouts. */
static const struct {uint16_t service, id; uint8_t tag;} requests[AstonX70QueryCount] = {
    {AstonX70Uim, 0x002f, 0x10}, {AstonX70Nas, 0x0024, 1}, {AstonX70Wds, 0x0022, 1},
    {AstonX70Dms, 0x002d, 1}, {AstonX70Nas, 0x004f, 0x14}, {AstonX70Wda, 0x0021, 0x11}
};
static uint16_t u16(const uint8_t *p) {return (uint16_t)(p[0] | (uint16_t)p[1] << 8);}
static uint32_t u32(const uint8_t *p) {return u16(p) | (uint32_t)u16(p + 2) << 16;}

uint32_t aston_x70_service(unsigned query)
{
    return query < AstonX70QueryCount ? requests[query].service : 0;
}

int aston_x70_request(unsigned query, uint16_t transaction, uint8_t out[QCOM_QMI_HEADER])
{
    if (query >= AstonX70QueryCount || !transaction || !out) return AstonX70Invalid;
    out[0] = QCOM_QMI_REQUEST;
    out[1] = (uint8_t)transaction; out[2] = (uint8_t)(transaction >> 8);
    out[3] = (uint8_t)requests[query].id; out[4] = (uint8_t)(requests[query].id >> 8);
    out[5] = out[6] = 0;
    return AstonX70Ok;
}

/* Read only presence. Skip subscription indices and variable-length application records.
 * Do not copy subscriber, operator, cell or application identifiers out of the packet. */
static int cards(const uint8_t *v, uint32_t n, AstonX70Status *out)
{
    if (n < 9 || v[8] > 2) return AstonX70Invalid;
    uint32_t at = 9;
    out->card_count = v[8];
    out->card_state[0] = out->card_state[1] = 0;
    for (unsigned i = 0; i < v[8]; ++i) {
        if (n - at < 6 || v[at] > 2) return AstonX70Invalid;
        out->card_state[i] = v[at];
        unsigned apps = v[at + 5];
        at += 6;
        for (unsigned j = 0; j < apps; ++j) {
            if (n - at < 14 || v[at + 6] > n - at - 14) return AstonX70Invalid;
            at += 14u + v[at + 6];
        }
    }
    return at == n ? AstonX70Ok : AstonX70Invalid;
}

/* Called after the complete TLV stream and operation result have been checked.
 * Keep unreported limits zero. Never guess a protocol from the SoC model. */
static int data_format(const QcomQmiMessage *m, AstonX70Format *out)
{
    AstonX70Format f = {0};
    uint32_t *const fields[] = {&f.link, &f.ul_protocol, &f.dl_protocol, 0, &f.dl_packets,
                                &f.dl_bytes, &f.ul_packets, &f.ul_bytes, 0, &f.dl_min_pad};
    unsigned seen = 0;
    for (uint32_t at = 0; at < m->length;) {
        unsigned tag = m->tlvs[at], n = u16(m->tlvs + at + 1);
        const uint8_t *v = m->tlvs + at + 3;
        at += 3 + n;
        if (tag < 0x10 || tag > 0x1a) continue;
        unsigned flag = 1u << (tag - 0x10);
        if (seen & flag) return AstonX70Invalid;
        seen |= flag;
        if (tag == 0x10) {
            if (n != 1 || *v > 1) return AstonX70Invalid;
            f.qos = *v;
        } else if (fields[tag - 0x11]) {
            if (n != 4) return AstonX70Invalid;
            *fields[tag - 0x11] = u32(v);
        }
    }
    if ((seen & 15) != 15) return AstonX70Invalid;
    *out = f;
    return AstonX70Ok;
}

static int decode(unsigned query, uint16_t transaction, const uint8_t *data, uint32_t length,
                  AstonX70Status *status, uint16_t *error)
{
    QcomQmiMessage msg;
    if (!status || !data || !transaction || query >= AstonX70QueryCount ||
        qcom_qmi_parse(data, length, &msg) || msg.length != length - QCOM_QMI_HEADER) return AstonX70Invalid;
    if (msg.type != QCOM_QMI_RESPONSE || msg.message != requests[query].id || msg.transaction != transaction)
        return AstonX70Waiting;
    const uint8_t *result = 0, *value = 0, *nr = 0;
    uint32_t bytes = 0;
    for (uint32_t at = 0; at < msg.length;) {
        if (msg.length - at < 3) return AstonX70Invalid;
        uint8_t tag = msg.tlvs[at];
        uint32_t n = u16(msg.tlvs + at + 1);
        at += 3;
        if (n > msg.length - at) return AstonX70Invalid;
        if (tag == 2) {
            if (result || n != 4) return AstonX70Invalid;
            result = msg.tlvs + at;
        } else if (query == AstonX70SignalInfo && tag == 0x17) {
            if (nr || n != 4) return AstonX70Invalid;
            nr = msg.tlvs + at;
        } else if (tag == requests[query].tag) {
            if (value) return AstonX70Invalid;
            value = msg.tlvs + at; bytes = n;
        }
        at += n;
    }
    if (!result) return AstonX70Invalid;
    if (u16(result) != 0 || u16(result + 2) != 0) {
        if (error) *error = u16(result + 2);
        return AstonX70Rejected;
    }
    if (!value && query != AstonX70SignalInfo) return AstonX70Invalid;
    AstonX70Status next = *status;
    if (query == AstonX70CardStatus) {
        if (cards(value, bytes, &next)) return AstonX70Invalid;
    } else if (query == AstonX70Registration) {
        if (bytes < 5 || bytes != 5u + value[4] || value[0] > 4 || value[2] > 2) return AstonX70Invalid;
        next.registration = value[0];
        next.packet_attach = value[2];
    } else if (query == AstonX70DataFormat) {
        if (data_format(&msg, &next.format)) return AstonX70Invalid;
    } else if (query == AstonX70OperatingMode) {
        if (bytes != 1 || (value[0] > 7 && value[0] != AstonX70ModeUnknown)) return AstonX70Invalid;
        next.mode = value[0];
    } else if (query == AstonX70SignalInfo) {
        /* All signal fields are optional. A successful request without LTE
         * or NR measurements is distinct from a failed QMI operation. */
        if (value && bytes != 6) return AstonX70Invalid;
        next.signal_valid = 0;
        next.lte_rsrp = next.nr_rsrp = 0;
        if (value && u16(value + 2) != 0x8000) {
            next.lte_rsrp = (int16_t)u16(value + 2);
            next.signal_valid |= AstonX70LteRsrp;
        }
        if (nr && u16(nr) != 0x8000) {
            next.nr_rsrp = (int16_t)u16(nr);
            next.signal_valid |= AstonX70NrRsrp;
        }
    } else {
        if (bytes != 1 || value[0] > 4) return AstonX70Invalid;
        next.packet_status = value[0];
    }
    next.valid |= (uint8_t)(1u << query);
    *status = next;
    return AstonX70Ok;
}

int aston_x70_reply(unsigned query, uint16_t transaction, const uint8_t *data, uint32_t length, AstonX70Status *status)
{
    return decode(query, transaction, data, length, status, 0);
}

/* MPSS is SMEM peer 1 but QRTR node 0. The low byte is the version. Only
 * instance 0 is used on this board. Subscription selection is a separate step. */
const QcomQrtrServer *aston_x70_endpoint(const AstonX70Control *link, uint32_t service)
{
    const QcomQrtr *q = &link->router;
    if (!q->hello_received || q->remote_node != AstonX70ModemNode) return 0;
    const QcomQrtrServer *match = 0;
    for (uint32_t i = 0; i < q->remote_count; ++i) {
        const QcomQrtrServer *s = qcom_qrtr_server(q, i);
        if (s->service != service || s->node != AstonX70ModemNode || !s->port ||
            s->port >= QCOM_QRTR_PORT_CTRL || s->instance != (service == AstonX70Voice ? 2u : 1u)) continue;
        if (match) return 0; /* ambiguous replacement, wait for DEL_SERVER */
        match = s;
    }
    return match;
}

static void invalidate(AstonX70Control *l, unsigned i)
{
    l->status.valid &= (uint8_t)~(1u << i);
    if (i == AstonX70CardStatus) {
        l->status.card_count = l->status.card_state[0] = l->status.card_state[1] = 0;
    } else if (i == AstonX70Registration) {
        l->status.registration = l->status.packet_attach = 0;
    } else if (i == AstonX70DataFormat) {
        l->status.format = (AstonX70Format){0};
    } else if (i == AstonX70OperatingMode) {
        l->status.mode = AstonX70ModeUnknown;
    } else if (i == AstonX70SignalInfo) {
        l->status.signal_valid = 0;
        l->status.lte_rsrp = l->status.nr_rsrp = 0;
    } else l->status.packet_status = 0;
    if (l->pending && l->query == i) {l->pending = 0; l->result = AstonX70Changed;}
}

void aston_x70_clear_basic(AstonX70Control *l)
{
    /* A SIM refresh must not interrupt the negotiated framing of an existing
     * data path. QRTR service withdrawal and peer reset still revoke it. */
    if (l) for (unsigned i = 0; i < AstonX70BasicCount; ++i) invalidate(l, i);
}

static void receive(void *context, QcomQrtr *router, uint32_t port, uint32_t node, uint32_t from,
                    const uint8_t *data, uint32_t length)
{
    AstonX70Control *l = context;
    if (router != &l->router || !l->pending || port != l->client_port) return;
    const QcomQrtrServer *s = &l->source[l->query];
    if (node != s->node || from != s->port) return;
    int rc = decode(l->query, l->transaction, data, length, &l->status, &l->protocol_error);
    if (rc == AstonX70Waiting || rc == AstonX70Invalid) return;
    if (l->query == AstonX70CardStatus &&
        (rc || (l->status.card_state[0] != 1 && l->status.card_state[1] != 1))) {
        invalidate(l, AstonX70Registration);
        invalidate(l, AstonX70PacketStatus);
    }
    l->pending = 0;
    l->result = rc;
}

int aston_x70_open(AstonX70Control *l, QcomQrtrSend send, void *context, uint32_t port)
{
    if (!l || !send || !port || port >= QCOM_QRTR_PORT_CTRL) return AstonX70Invalid;
    *l = (AstonX70Control){0};
    l->status.mode = AstonX70ModeUnknown;
    l->client_port = port;
    qcom_qrtr_init(&l->router, AstonX70AppsNode, send, context);
    l->router.addressed_resumes = 1;
    if (qcom_qrtr_directory(&l->router, l->servers, AstonX70Servers) ||
        qcom_qrtr_add_client(&l->router, port, receive, l)) return AstonX70Invalid;
    qcom_qrtr_start(&l->router);
    return l->router.hello_sent ? AstonX70Ok : AstonX70Transport;
}

void aston_x70_close(AstonX70Control *l)
{
    l->status = (AstonX70Status){.mode = AstonX70ModeUnknown};
    l->protocol_error = 0;
    l->pending = 0; l->result = AstonX70Changed;
    l->router.remote_count = 0;
    l->router.hello_received = l->router.hello_sent = 0;
    l->router.remote_node = QCOM_QRTR_NODE_BROADCAST;
}

int aston_x70_feed(AstonX70Control *l, const uint8_t *p, uint32_t n)
{
    QcomQrtrFrame f;
    if (!l || qcom_qrtr_decode(p, n, 1, &f) || f.src_node != AstonX70ModemNode || !f.size)
        return AstonX70Invalid;
    const uint32_t type = f.type, dest = f.dst_node, size = f.size;
    if (f.body - size != ((0u - size) & 3u) && (p[0] != 1 || f.body != size)) return AstonX70Invalid;
    int addressed = type == QCOM_QRTR_DATA || type == QCOM_QRTR_RESUME_TX;
    if (dest != AstonX70AppsNode && (dest != QCOM_QRTR_NODE_BROADCAST || addressed))
        return AstonX70Invalid;
    if (!addressed && (f.src_port != QCOM_QRTR_PORT_CTRL || f.dst_port != QCOM_QRTR_PORT_CTRL))
        return AstonX70Invalid;
    if (addressed && (!f.src_port || f.src_port >= QCOM_QRTR_PORT_CTRL ||
                      !f.dst_port || f.dst_port >= QCOM_QRTR_PORT_CTRL)) return AstonX70Invalid;
    if (type == QCOM_QRTR_RESUME_TX && (size < 20 || u32(f.data + 4) != AstonX70ModemNode ||
                                        u32(f.data + 8) != f.src_port))
        return AstonX70Invalid;
    if (type != QCOM_QRTR_HELLO && !l->router.hello_received) return AstonX70Changed;
    if ((type == QCOM_QRTR_NEW_SERVER || type == QCOM_QRTR_DEL_SERVER) &&
        (size < 20 || u32(f.data + 12) != AstonX70ModemNode))
        return AstonX70Invalid;
    int update = type == QCOM_QRTR_NEW_SERVER || type == QCOM_QRTR_DEL_SERVER;
    const QcomQrtrServer *old = update ? aston_x70_endpoint(l, AstonX70Uim) : 0;
    uint32_t uim_port = old ? old->port : 0;
    if (qcom_qrtr_dispatch(&l->router, &f)) return AstonX70Invalid;
    if (type == QCOM_QRTR_BYE) aston_x70_close(l);
    if (update) {
        /* The UIM service may disappear while a refresh is outstanding or
         * after it timed out. Its old card sample need not still be valid. */
        const QcomQrtrServer *uim = aston_x70_endpoint(l, AstonX70Uim);
        if (uim_port && (!uim || uim->port != uim_port)) {
            invalidate(l, AstonX70Registration);
            invalidate(l, AstonX70PacketStatus);
        }
        for (unsigned i = 0; i < AstonX70QueryCount; ++i) {
            if (!(l->status.valid & (1u << i)) && !(l->pending && l->query == i)) continue;
            const QcomQrtrServer *s = aston_x70_endpoint(l, aston_x70_service(i));
            if (s && s->port == l->source[i].port) continue;
            invalidate(l, i);
        }
    }
    return AstonX70Ok;
}

int aston_x70_query(AstonX70Control *l, unsigned query, uint64_t now_ms)
{
    uint8_t request[QCOM_QMI_HEADER];
    if (!l || query >= AstonX70QueryCount) return AstonX70Invalid;
    if (l->pending) return AstonX70Busy;
    const QcomQrtrServer *s = aston_x70_endpoint(l, aston_x70_service(query));
    if (!s) return AstonX70NoEndpoint;
    if (++l->transaction == 0) ++l->transaction;
    if (aston_x70_request(query, l->transaction, request)) return AstonX70Invalid;
    invalidate(l, query);
    l->protocol_error = 0;
    l->query = (uint8_t)query; l->source[query] = *s;
    l->started_ms = now_ms; l->pending = 1; l->result = AstonX70Waiting;
    if (qcom_qrtr_send_data(&l->router, l->client_port, s->node, s->port, request, sizeof request)) {
        l->pending = 0; l->result = AstonX70Transport;
    }
    return l->result;
}

int aston_x70_poll(AstonX70Control *l, uint64_t now_ms)
{
    if (l->pending && (now_ms < l->started_ms || now_ms - l->started_ms >= 3000)) {
        l->pending = 0; l->result = AstonX70Timeout;
    }
    return l->result;
}
