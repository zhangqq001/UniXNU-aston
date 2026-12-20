// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../AstonX70Link.h"
#include "../AstonX70Firmware.h"
#include "../QcomSmp2p.h"

static unsigned checks;
#define CHECK(x) do { if (!(x)) {fprintf(stderr, "line %d: %s\n", __LINE__, #x); exit(1);} ++checks; } while (0)
static uint32_t read32(const uint8_t *p)
{
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static void put32(uint8_t *p, uint32_t v) {for (unsigned i = 0; i < 4; ++i) p[i] = (uint8_t)(v >> (8 * i));}
static unsigned frame(uint8_t *p, uint32_t type, uint32_t from, uint32_t to, const void *payload, unsigned n)
{
    put32(p, 1); put32(p + 4, type); put32(p + 8, 0); put32(p + 12, from);
    put32(p + 16, 0); put32(p + 20, n); put32(p + 24, 1); put32(p + 28, to);
    memset(p + 32, 0, (n + 3) & ~3u); memcpy(p + 32, payload, n);
    return 32 + ((n + 3) & ~3u);
}
static unsigned ctrl(uint8_t *p, uint32_t type, uint32_t service, uint32_t instance, uint32_t port)
{
    uint8_t payload[20] = {0};
    put32(payload, type); put32(payload + 4, service); put32(payload + 8, instance); put32(payload + 16, port);
    return frame(p, type, QCOM_QRTR_PORT_CTRL, QCOM_QRTR_PORT_CTRL, payload, sizeof payload);
}
static unsigned response(uint8_t *p, unsigned i, uint16_t txn)
{
    static const uint8_t uim[] = {
        0,0,0,0,0,0,0,0,2,
        1,0,0,0,0,1, 2,7,0,0,0,0,3,0,0,0,0,0,0,0,0,0,0,
        1,0,0,0,0,0
    };
    static const uint8_t nas[] = {1,1,1,2,2,8,12};
    static const uint8_t wds[] = {2};
    static const uint8_t *const values[] = {uim, nas, wds};
    static const uint8_t sizes[] = {sizeof uim, sizeof nas, sizeof wds};
    static const uint8_t ids[] = {0x2f, 0x24, 0x22};
    uint8_t msg[96] = {2,0,0,0,0,0,0, 2,4,0,0,0,0,0, 1,0,0};
    msg[1] = (uint8_t)txn; msg[2] = (uint8_t)(txn >> 8); msg[3] = ids[i];
    msg[5] = (uint8_t)(10 + sizes[i]); msg[14] = i ? 1 : 16; msg[15] = sizes[i];
    memcpy(msg + 17, values[i], sizes[i]);
    memcpy(p, msg, 17 + sizes[i]);
    return 17 + sizes[i];
}

static unsigned packets;
static int sink(void *arg, const uint8_t *p, uint32_t bytes)
{
    (void)arg;
    CHECK(p && bytes >= 32 && bytes <= 512);
    ++packets;
    return 0;
}

static void test_parser(void)
{
    uint8_t b[160], req[7];
    AstonX70Status status = {0};
    CHECK(aston_x70_request(3, 1, req) == AstonX70Invalid);
    CHECK(aston_x70_request(1, 0, req) == AstonX70Invalid);
    for (unsigned i = 0; i < 3; ++i) {
        unsigned n = response(b, i, 0x1234);
        CHECK(aston_x70_request(i, 0x1234, req) == 0);
        CHECK(req[0] == 0 && req[1] == 0x34 && req[2] == 0x12 && req[3] == b[3] && !req[4] && !req[5] && !req[6]);
        CHECK(aston_x70_reply(i, 0x1235, b, n, &status) == AstonX70Waiting);
        AstonX70Status old = status;
        for (unsigned len = 0; len < n; ++len) {
            CHECK(aston_x70_reply(i, 0x1234, b, len, &status) == AstonX70Invalid);
            CHECK(!memcmp(&old, &status, sizeof old));
        }
        b[10] = 1;
        CHECK(aston_x70_reply(i, 0x1234, b, n, &status) == AstonX70Rejected);
        b[10] = 0;
        memcpy(b + n, b + 7, 7); b[5] += 7;
        CHECK(aston_x70_reply(i, 0x1234, b, n + 7, &status) == AstonX70Invalid);
        b[5] -= 7;
        if (!i) {
            b[38] = 0xff; /* corrupt first application length */
            CHECK(aston_x70_reply(i, 0x1234, b, n, &status) == AstonX70Invalid);
            n = response(b, i, 0x1234);
            b[25] = 3;
            CHECK(aston_x70_reply(i, 0x1234, b, n, &status) == AstonX70Invalid);
            b[25] = 2;
        }
        CHECK(!memcmp(&old, &status, sizeof old));
        CHECK(aston_x70_reply(i, 0x1234, b, n, &status) == 0);
    }
    CHECK(status.valid == 7 && status.card_count == 2 && status.card_state[0] == 1 && status.card_state[1] == 1);
    CHECK(status.registration == 1 && status.packet_attach == 1 && status.packet_status == 2);
}

static void test_router(void)
{
    AstonX70Control l;
    uint8_t b[256], r[128];
    CHECK(aston_x70_open(&l, sink, NULL, 0x4000) == 0);
    CHECK(aston_x70_query(&l, 0, 20) == AstonX70NoEndpoint);
    CHECK(!aston_x70_feed(&l, b, ctrl(b, 2, 0, 0, 0)));
    CHECK(packets == 1); /* private client generates no NEW_SERVER */
    CHECK(qcom_qrtr_directory(&l.router, l.servers, 1) < 0);
    for (unsigned i = 0; i < 51; ++i)
        CHECK(!aston_x70_feed(&l, b, ctrl(b, 4, 1000 + i, 1, 500 + i)));
    for (unsigned i = 0; i < 3; ++i) {
        uint32_t svc = aston_x70_service(i);
        CHECK(!aston_x70_feed(&l, b, ctrl(b, 4, svc, 1, 10 + i)));
        CHECK(aston_x70_endpoint(&l, svc) && aston_x70_endpoint(&l, svc)->port == 10 + i);
        CHECK(aston_x70_query(&l, i, 5000) == AstonX70Waiting);
        CHECK(aston_x70_query(&l, i, 5000) == AstonX70Busy);
        unsigned n = response(r, i, l.transaction);
        CHECK(!aston_x70_feed(&l, b, frame(b, 1, 24, 0x4000, r, n)));
        CHECK(aston_x70_poll(&l, 5001) == AstonX70Waiting);
        CHECK(!aston_x70_feed(&l, b, frame(b, 1, 10 + i, 0x4000, r, n)));
        CHECK(aston_x70_poll(&l, 5002) == 0);
    }
    CHECK(l.router.remote_count == 54 && l.status.valid == 7);
    CHECK(aston_x70_query(&l, 0, 5003) == AstonX70Waiting);
    CHECK(aston_x70_poll(&l, 8003) == AstonX70Timeout && l.status.valid == 6);
    CHECK(!aston_x70_feed(&l, b, ctrl(b, 5, 11, 1, 10)));
    CHECK(l.status.valid == 0 && l.status.card_count == 0 && l.status.packet_status == 0);
    CHECK(!aston_x70_feed(&l, b, ctrl(b, 4, 11, 1, 10)));
    CHECK(aston_x70_query(&l, 0, 8000) == AstonX70Waiting);
    CHECK(!aston_x70_feed(&l, b, ctrl(b, 4, 7, 1, 10)));
    CHECK(aston_x70_poll(&l, 8001) == AstonX70Changed);
    CHECK(!aston_x70_feed(&l, b, ctrl(b, 5, 11, 1, 10)));
    CHECK(aston_x70_endpoint(&l, 7) && aston_x70_endpoint(&l, 7)->port == 10);
    CHECK(aston_x70_query(&l, 1, UINT64_C(4294967200)) == AstonX70Waiting);
    CHECK(aston_x70_poll(&l, UINT64_C(4294970199)) == AstonX70Waiting);
    CHECK(aston_x70_poll(&l, UINT64_C(4294970200)) == AstonX70Timeout);
    CHECK(!aston_x70_feed(&l, b, ctrl(b, 4, 3, 1, 71)));
    CHECK(!aston_x70_endpoint(&l, 3));
    CHECK(!aston_x70_feed(&l, b, ctrl(b, 5, 3, 1, 71)));
    CHECK(aston_x70_endpoint(&l, 3));
    CHECK(qcom_qrtr_send_data(&l.router, 1, 0, 10, r, UINT32_MAX) < 0);
    for (unsigned i = 0; i < 75; ++i) CHECK(!aston_x70_feed(&l, b, ctrl(b, 4, 200 + i, 1, 700 + i)));
    CHECK(l.router.remote_count == 128 && l.router.remote_dropped == 1);
    ctrl(b, 4, 1, 1, 1); b[8] = 2;
    CHECK(aston_x70_feed(&l, b, 52) == AstonX70Invalid);
    b[8] = 0; b[44] = 2;
    CHECK(aston_x70_feed(&l, b, 52) == AstonX70Invalid);
    b[44] = 0; b[32] = 5;
    CHECK(aston_x70_feed(&l, b, 52) == AstonX70Invalid);
    CHECK(!aston_x70_feed(&l, b, ctrl(b, 3, 0, 0, 0)));
    CHECK(!l.router.remote_count && !l.router.hello_received && !l.status.valid);
    CHECK(aston_x70_feed(&l, b, ctrl(b, 4, 3, 1, 20)) == AstonX70Changed);
    CHECK(!aston_x70_feed(&l, b, ctrl(b, 2, 0, 0, 0)));
    CHECK(l.router.hello_sent && l.router.hello_received);
}

static void test_survey(void)
{
    static uint32_t data[0x20000 / 4], copy[0x20000 / 4];
    QcomSmem smem = {(volatile uint8_t *)data, sizeof data};
    QcomSmemPartition part;
    AstonX70Survey survey;
    CHECK(aston_x70_survey(&smem, &survey) == QcomSmemNoTable);
    uint32_t *toc = data + (sizeof data - 4096)/4, *p = data + 0x1000/4;
    toc[0] = 0x434f5424; toc[1] = toc[2] = 1;
    toc[8] = 0x1000; toc[9] = 0x18000; toc[11] = 1; toc[12] = 64;
    p[0] = 0x54525024; p[1] = 1; p[2] = p[4] = 0x18000; p[3] = 32;
    CHECK(!qcom_smem_partition(&smem, 0, 1, &part));
    CHECK(!aston_x70_survey(&smem, &survey) && !survey.items && !survey.slave_present);
    CHECK(!qcom_smem_alloc(&smem, &part, 435, QCOM_SMP2P_ITEM_BYTES));
    CHECK(!qcom_smem_alloc(&smem, &part, 478, 32));
    uint32_t off, bytes;
    CHECK(!qcom_smem_find(&smem, &part, 435, &off, &bytes));
    QcomSmp2p peer;
    qcom_smp2p_init_out(&peer, data + off/4, 1, 0);
    CHECK(qcom_smp2p_add_entry(&peer, "slave-kernel") == 0);
    CHECK(qcom_smp2p_add_entry(&peer, "ipa") == 1);
    CHECK(qcom_smp2p_update(&peer, 0, 0xff, 6));
    CHECK(qcom_smp2p_update(&peer, 1, 0xff, 4));
    memcpy(copy, data, sizeof data);
    CHECK(!aston_x70_survey(&smem, &survey) && survey.items == 5);
    CHECK(survey.slave_present && survey.slave == 6 && survey.ipa_present && survey.ipa == 4);
    CHECK(!memcmp(data, copy, sizeof data));
    data[off/4+2] = 2;
    CHECK(!aston_x70_survey(&smem, &survey) && !survey.slave_present);
    CHECK(!qcom_smem_alloc(&smem, &part, 479, 8));
    CHECK(aston_x70_survey(&smem, &survey) == QcomSmemCorrupt);
}

static int header(void *ctx, uint64_t at, void *to, size_t len)
{
    if (at > 180 || len > 180 - at) return -1;
    memcpy(to, (uint8_t *)ctx + at, len);
    return 0;
}
typedef struct {uint8_t *head; uint64_t fail_at;} ReadTest;
static int fake_image(void *ctx, uint64_t at, void *to, size_t len)
{
    ReadTest *test = ctx;
    if (at < 180) return header(test->head, at, to, len);
    if (len > 65536 || at == test->fail_at) return -1;
    memset(to, (int)(at >> 12), len);
    return 0;
}
static int all_bytes(const uint8_t *p, size_t n, uint8_t val)
{
    for (size_t i = 0; i < n; ++i) if (p[i] != val) return 0;
    return 1;
}
static void test_prepare(uint8_t *h)
{
    static uint8_t result[0xc000], metadata[0x1000];
    uint8_t *a = h + 84, *b = h + 116;
    put32(a + 12, 0); put32(b + 12, 0x8000);
    put32(a + 24, QCOM_MDT_RELOCATABLE); put32(b + 24, QCOM_MDT_RELOCATABLE);
    ReadTest src = {h, 0};
    AstonX70Ram ram = {result + 32, metadata + 32, 0x9000, 436};
    QcomMdtImage img;
    AstonX70Layout out;
    memset(result, 0x55, sizeof result); memset(metadata, 0x66, sizeof metadata);
    CHECK(!aston_x70_prepare(2, &img, 0x3100, fake_image, &src, &ram, &out));
    CHECK(out.metadata == 436 && out.span == 0x9000 && out.file_bytes == 0x600);
    CHECK(!memcmp(ram.metadata, h, 180) && all_bytes(ram.metadata + 180, 256, 3));
    CHECK(all_bytes(ram.image, 512, 1) && all_bytes(ram.image + 512, 0x8000 - 512, 0));
    CHECK(all_bytes(ram.image + 0x8000, 1024, 2) && all_bytes(ram.image + 0x8400, 0xc00, 0));
    CHECK(all_bytes(result, 32, 0x55) && all_bytes(ram.image + 0x9000, sizeof result - 32 - 0x9000, 0x55));
    CHECK(all_bytes(metadata, 32, 0x66) && all_bytes(ram.metadata + 436, sizeof metadata - 32 - 436, 0x66));
    --ram.capacity;
    CHECK(aston_x70_prepare(2, &img, 0x3100, fake_image, &src, &ram, &out) == QcomMdtTooSmall && !out.span);
    ++ram.capacity; --ram.metadata_capacity;
    CHECK(aston_x70_prepare(2, &img, 0x3100, fake_image, &src, &ram, &out) == QcomMdtTooSmall);
    ++ram.metadata_capacity; ram.metadata = ram.image + 0x8fff;
    CHECK(aston_x70_prepare(2, &img, 0x3100, fake_image, &src, &ram, &out) == QcomMdtOutside);
    ram.metadata = metadata + 32;
    CHECK(ram.image[0] == 1 && ram.image[0x8000] == 2);
    for (unsigned i = 1; i <= 3; ++i) {
        src.fail_at = 4096 * i;
        memset(ram.image, 0xaa, ram.capacity); memset(ram.metadata, 0xbb, ram.metadata_capacity);
        CHECK(aston_x70_prepare(2, &img, 0x3100, fake_image, &src, &ram, &out) == QcomMdtReadError);
        CHECK(!out.span && !out.file_bytes && all_bytes(ram.image, ram.capacity, 0) && all_bytes(ram.metadata, 436, 0));
        CHECK(ram.image[0x9000] == 0x55 && ram.metadata[436] == 0x66);
    }
}
static void test_firmware(void)
{
    uint8_t h[180] = {0x7f,'E','L','F',1,1,1};
    QcomMdtImage img;
    AstonX70Layout layout;
    put32(h + 28, 52); h[42] = 32; h[44] = 4;
    put32(h + 52 + 16, sizeof h); put32(h + 52 + 24, 0x07000000);
    uint8_t *a = h + 84, *b = a + 32, *hash = b + 32;
    put32(a, 1); put32(a + 4, 4096); put32(a + 16, 0x200); put32(a + 20, 0x1000);
    put32(b, 1); put32(b + 4, 8192); put32(b + 16, 0x400); put32(b + 20, 0x1000);
    put32(hash + 4, 0x3000); put32(hash + 16, 256); put32(hash + 24, QCOM_MDT_TYPE_HASH);
    for (unsigned i = 0; i < 3; ++i) {
        const AstonX70Region *r = &aston_x70_regions[i];
        put32(a + 12, r->first_address);
        put32(b + 12, r->first_address + r->size - 0x1000);
        put32(a + 24, r->relocatable ? QCOM_MDT_RELOCATABLE : 0);
        put32(b + 24, r->relocatable ? QCOM_MDT_RELOCATABLE : 0);
        CHECK(!aston_x70_layout(i, &img, 0x3100, header, h, &layout));
        CHECK(layout.loads == 2 && layout.span == r->size && layout.metadata == sizeof h + 256);
        CHECK(aston_x70_layout(i, &img, 0x30ff, header, h, &layout) < 0 && !layout.loads);
        put32(b + 12, r->first_address + r->size - 0xfff);
        CHECK(aston_x70_layout(i, &img, 0x3100, header, h, &layout) == QcomMdtOutside);
        put32(b + 12, r->first_address + 0xfff);
        CHECK(aston_x70_layout(i, &img, 0x3100, header, h, &layout) == QcomMdtBadHeaders);
        put32(b + 12, r->first_address + 0x1000); put32(b + 4, 4100);
        CHECK(aston_x70_layout(i, &img, 0x3100, header, h, &layout) == QcomMdtBadHeaders);
        put32(b + 4, 8192);
    }
    CHECK(aston_x70_layout(3, &img, 0x3100, header, h, &layout) == QcomMdtOutside);
    test_prepare(h);
}

/* Jam the sender while the receiver is processing a complete frame. The
 * peer cannot recycle its buffer until a later poll actually emits RX_DONE. */
static void test_credit(unsigned reuse)
{
    QcomGlink g;
    uint8_t tx[128] = {0}, rx[128] = {0}, storage[32] = {0};
    uint32_t th = 0, tt = 0, rh = 0, rt = 0;
    QcomGlinkFifo out = {&th, &tt, tx, sizeof tx}, in = {&rh, &rt, rx, sizeof rx};
    qcom_glink_init(&g, out, in, NULL, NULL);
    g.features = reuse;
    g.version_sent = g.version_agreed = 1;
    QcomGlinkClient client = {0};
    QcomGlinkChannel *c = qcom_glink_channel(&g, "IPCRTR", sizeof storage, 1, storage, &client, NULL, 1);
    CHECK(c);
    c->remote_open = c->up = c->open_sent = c->open_acked = c->local[0].advertised = 1;
    c->rcid = 3;
    th = 104;
    put32(rx, QCOM_GLINK_TX_DATA | 3u << 16); put32(rx + 4, 1);
    put32(rx + 8, 4); put32(rx + 16, 0xaabbccdd);
    rh = 24;
    CHECK(qcom_glink_poll(&g) == 1 && g.rx_data == 1 && read32(storage) == 0xaabbccdd);
    CHECK(c->local[0].busy && c->local[0].advertised && th == 112 && tx[104] == QCOM_GLINK_READ_NOTIF);
    /* An early reuse must not be delivered while its ACK is pending. */
    memcpy(rx + 24, rx, 24); rx[40] = 0; rh = 48;
    CHECK(qcom_glink_poll(&g) == 1 && g.rx_data == 1 && g.dropped == 1 && read32(storage) == 0xaabbccdd);
    tt = th;
    uint32_t ack = th;
    CHECK(qcom_glink_poll(&g) == 0 && !c->local[0].busy && c->local[0].advertised);
    CHECK(tx[ack] == (reuse ? QCOM_GLINK_RX_DONE_W_REUSE : QCOM_GLINK_RX_DONE) && read32(tx + ack + 4) == 1);
    CHECK(th == (reuse ? 0u : 16u) && (reuse || tx[0] == QCOM_GLINK_INTENT));
    uint32_t before = th;
    CHECK(!qcom_glink_poll(&g) && th == before && g.rx_data == 1);
    /* Interrupted and inconsistent fragments must never become short QMI messages. */
    rt = 0; rh = 48;
    put32(rx + 12, 4); rx[24] = QCOM_GLINK_TX_DATA_CONT;
    CHECK(qcom_glink_poll(&g) == 2 && g.rx_data == 2 && read32(storage + 4) == 0xaabbcc00);
    rt = 0; put32(rx + 12, 5);
    CHECK(qcom_glink_poll(&g) == 2 && g.rx_data == 2 && !c->local[0].busy);
    rt = 24;
    CHECK(qcom_glink_poll(&g) == 1 && g.rx_data == 2 && !c->local[0].busy);
    /* One remote credit per ID, even when there is a free slot before it. */
    c->remote[7].valid = c->remote[7].busy = 1;
    c->remote[7].size = 64; c->remote[7].id = 55;
    rt = 0; rh = 16; put32(rx, QCOM_GLINK_INTENT | 3u << 16); put32(rx + 4, 1);
    put32(rx + 8, 128); put32(rx + 12, 55);
    CHECK(qcom_glink_poll(&g) == 1 && c->remote[7].busy && !c->remote[0].valid && c->remote[7].size == 64);
    rt = 0; c->remote[7].busy = 0;
    CHECK(qcom_glink_poll(&g) == 1 && !c->remote[0].valid && c->remote[7].size == 128);
    for (unsigned k = 0; k < QCOM_GLINK_MAX_REMOTE_INTENTS; ++k) {
        c->remote[k].valid = c->remote[k].busy = 1;
        c->remote[k].size = 128; c->remote[k].id = k + 1;
    }
    rt = 0; put32(rx + 8, 4096);
    CHECK(qcom_glink_poll(&g) == 1);
    for (unsigned k = 0; k < QCOM_GLINK_MAX_REMOTE_INTENTS; ++k)
        CHECK(c->remote[k].busy && c->remote[k].id == k + 1 && c->remote[k].size == 128);
    CHECK(qcom_glink_send(&g, c, rx, UINT32_MAX) == QcomGlinkTooBig);
}

static uint8_t peer_last[512];
static unsigned peer_received, peer_length;
static void peer_rx(void *ctx, QcomGlinkChannel *c, const uint8_t *p, uint32_t n)
{
    (void)ctx; (void)c;
    CHECK(n >= 32 && n <= sizeof peer_last);
    memcpy(peer_last, p, n); peer_length = n; ++peer_received;
}
static void cycle(AstonX70Link *l, QcomGlink *peer, uint64_t now)
{
    for (unsigned i = 0; i < 6; ++i) {
        CHECK(qcom_glink_poll(peer) >= 0);
        CHECK(aston_x70_pump(l, now) >= 0);
    }
}
static void test_link(void)
{
    static QcomGlink apps, peer;
    static uint8_t a[16384], b[16384], rx[17408*10], remote[512*10];
    static uint32_t d[4];
    static AstonX70Link l;
    QcomGlinkFifo tx = {d+1,d,a,sizeof a}, in = {d+3,d+2,b,sizeof b};
    qcom_glink_init(&apps, tx, in, NULL, NULL);
    qcom_glink_init(&peer, in, tx, NULL, NULL);
    CHECK(aston_x70_attach(&l, &apps, rx, sizeof rx - 1) == AstonX70Invalid);
    CHECK(!aston_x70_attach(&l, &apps, rx, sizeof rx));
    CHECK(aston_x70_attach(&l, &apps, rx, sizeof rx) == AstonX70Busy);
    QcomGlinkClient client = {NULL, peer_rx};
    QcomGlinkChannel *pc = qcom_glink_channel(&peer, "IPCRTR", 512, 10, remote, &client, NULL, 1);
    CHECK(pc);
    cycle(&l, &peer, 10);
    CHECK(pc->up && l.up && peer_received == 1 && read32(peer_last + 4) == QCOM_QRTR_HELLO);
    uint8_t p[180], data[100];
    CHECK(!qcom_glink_send(&peer, pc, p, ctrl(p, 2, 0, 0, 0)));
    CHECK(!qcom_glink_send(&peer, pc, p, ctrl(p, 4, 11, 1, 90)));
    cycle(&l, &peer, 20);
    CHECK(peer_received == 2 && read32(peer_last + 4) == QCOM_QRTR_NEW_SERVER &&
          read32(peer_last + 36) == 64 && read32(peer_last + 40) == 0x101 &&
          read32(peer_last + 44) == 1 && read32(peer_last + 48) == AstonX70LocatorPort);
    /* Query for the domain in modemr.jsn. */
    uint8_t ask[] = {0,7,0,0x21,0,18,0,1,15,0,'g','p','s','/','g','p','s','_','s','e','r','v','i','c','e'};
    CHECK(!qcom_glink_send(&peer, pc, p, frame(p, 1, 94, AstonX70LocatorPort, ask, sizeof ask)));
    cycle(&l, &peer, 20);
    CHECK(peer_received == 3 && read32(peer_last + 4) == QCOM_QRTR_DATA &&
          read32(peer_last + 12) == AstonX70LocatorPort && read32(peer_last + 28) == 94);
    QcomQmiMessage answer;
    CHECK(!qcom_qmi_parse(peer_last + 32, read32(peer_last + 20), &answer) && answer.type == 2 &&
          answer.message == 0x21 && answer.transaction == 7);
    uint32_t size;
    const uint8_t *domain = qcom_qmi_tlv(&answer, 0x12, &size);
    CHECK(domain && size == 28 && domain[0] == 1 && domain[1] == 17 &&
          !memcmp(domain + 2, "msm/modem/root_pd", 17) && read32(domain + 19) == 180);
    ask[8] = 16;
    CHECK(!qcom_glink_send(&peer, pc, p, frame(p, 1, 94, AstonX70LocatorPort, ask, sizeof ask)));
    cycle(&l, &peer, 20);
    CHECK(peer_received == 3 && l.locator_received == 2 && l.locator_answered == 1);
    CHECK(aston_x70_query(&l.control, 0, 21) == AstonX70Waiting);
    cycle(&l, &peer, 22);
    CHECK(peer_received == 4 && read32(peer_last + 28) == 90 && peer_last[35] == 0x2f);
    unsigned n = response(data, 0, l.control.transaction);
    n = frame(p, 1, 90, 0x4000, data, n);
    put32(p + 16, 1);
    CHECK(!qcom_glink_send(&peer, pc, p, n));
    cycle(&l, &peer, 23);
    CHECK(l.control.status.valid == 1 && l.control.status.card_count == 2);
    CHECK(peer_received == 5 && read32(peer_last + 4) == QCOM_QRTR_RESUME_TX);
    CHECK(peer_length == 52 && read32(peer_last + 8) == 1 && read32(peer_last + 12) == 0x4000);
    CHECK(!read32(peer_last + 16) && read32(peer_last + 20) == 20);
    CHECK(!read32(peer_last + 24) && read32(peer_last + 28) == 90);
    CHECK(read32(peer_last + 32) == 7 && read32(peer_last + 36) == 1 && read32(peer_last + 40) == 0x4000);
    CHECK(!read32(peer_last + 44) && !read32(peer_last + 48));
    uint8_t resume[20] = {7,0,0,0, 0,0,0,0, 90};
    n = frame(p, 7, 90, 0x4000, resume, 20);
    CHECK(!aston_x70_feed(&l.control, p, n));
    CHECK(aston_x70_feed(&l.control, p, n + 1) == AstonX70Invalid);
    p[40] = 91;
    CHECK(aston_x70_feed(&l.control, p, n) == AstonX70Invalid);
    CHECK(aston_x70_query(&l.control, 0, 24) == AstonX70Waiting);
    n = response(data, 0, l.control.transaction);
    n = frame(p, 1, 90, 0x4000, data, n);
    CHECK(!qcom_glink_send(&peer, pc, p, n));
    cycle(&l, &peer, 3024);
    CHECK(l.control.result == AstonX70Timeout && !l.count && peer_received == 5 && !l.control.status.valid);
    /* An explicit sweep can start before the NAS and WDS ports appear. */
    CHECK(aston_x70_sample(&l, 3030) == AstonX70Waiting);
    CHECK(aston_x70_sample(&l, 3030) == AstonX70Busy);
    for (unsigned i = 0; i < 3; ++i) {
        if (i) CHECK(!qcom_glink_send(&peer, pc, p, ctrl(p, 4, aston_x70_service(i), 1, 90 + i)));
        cycle(&l, &peer, 3031 + i * 2);
        CHECK(peer_received == 6 + i && read32(peer_last + 28) == 90 + i && peer_last[32] == 0);
        uint8_t expected[7];
        CHECK(!aston_x70_request(i, l.control.transaction, expected) && !memcmp(expected, peer_last + 32, 7));
        CHECK(l.scan.active && l.scan.next == i && l.scan.transaction == l.control.transaction);
        n = response(data, i, l.control.transaction);
        CHECK(!qcom_glink_send(&peer, pc, p, frame(p, 1, 90 + i, AstonX70ClientPort, data, n)));
        cycle(&l, &peer, 3032 + i * 2);
    }
    CHECK(!l.scan.active && l.scan.result == AstonX70Ok && l.control.status.valid == 7);
    CHECK(l.control.status.registration == 1 && l.control.status.packet_attach == 1);
    CHECK(aston_x70_sample(&l, 3100) == AstonX70Waiting && !l.control.status.valid);
    cycle(&l, &peer, 3101);
    response(data, 0, l.control.transaction);
    data[25] = 0; data[15] = 9; data[5] = 19;
    CHECK(!qcom_glink_send(&peer, pc, p, frame(p, 1, 90, AstonX70ClientPort, data, 26)));
    cycle(&l, &peer, 3102);
    CHECK(!l.scan.active && l.scan.result == AstonX70Ok && l.control.status.valid == 1 && !l.control.status.card_count);
    CHECK(peer_received == 9 && !l.control.pending);
    CHECK(aston_x70_sample(&l, 3200) == AstonX70Waiting);
    cycle(&l, &peer, 3201);
    n = response(data, 0, l.control.transaction);
    CHECK(!qcom_glink_send(&peer, pc, p, frame(p, 1, 90, AstonX70ClientPort, data, n)));
    cycle(&l, &peer, 3202);
    CHECK(l.control.pending && l.scan.next == 1);
    CHECK(!qcom_glink_send(&peer, pc, p, ctrl(p, 5, 11, 1, 90)));
    cycle(&l, &peer, 3203);
    CHECK(!l.scan.active && l.scan.result == AstonX70Changed && !l.control.pending && !l.control.status.valid);
    CHECK(aston_x70_sample(&l, 3210) == AstonX70Waiting && !l.control.pending);
    cycle(&l, &peer, 15209);
    CHECK(l.scan.active);
    cycle(&l, &peer, 15210);
    CHECK(!l.scan.active && l.scan.result == AstonX70Timeout);
    CHECK(aston_x70_sample(&l, 16000) == AstonX70Waiting);
    cycle(&l, &peer, 15999);
    CHECK(!l.scan.active && l.scan.result == AstonX70Timeout);
    CHECK(aston_x70_sample(&l, 16010) == AstonX70Waiting);
    CHECK(!qcom_glink_send(&peer, pc, p, ctrl(p, 3, 0, 0, 0)));
    cycle(&l, &peer, 16011);
    CHECK(!l.control.status.valid && !l.control.router.remote_count && l.resets == 1);
    CHECK(!l.scan.active && l.scan.result == AstonX70Changed && aston_x70_sample(&l, 16011) == AstonX70NoEndpoint);
    aston_x70_detach(&l);
    CHECK(!l.up && !l.glink && !l.channel);
}

static void replay(void)
{
    AstonX70Control l;
    QcomQrtr old;
    uint8_t p[64];
    CHECK(!aston_x70_open(&l, sink, NULL, 0x4000));
    qcom_qrtr_init(&old, 1, sink, NULL);
    unsigned n = ctrl(p, 2, 0, 0, 0);
    CHECK(!aston_x70_feed(&l, p, n) && !qcom_qrtr_receive(&old, p, n));
    unsigned service, version, instance, port, count = 0;
    while (scanf("%u%u%u%u", &service, &version, &instance, &port) == 4) {
        n = ctrl(p, 4, service, (instance << 8) | version, port);
        CHECK(!aston_x70_feed(&l, p, n) && !qcom_qrtr_receive(&old, p, n));
        ++count;
    }
    CHECK(feof(stdin) && count > 32 && l.router.remote_count == count && !l.router.remote_dropped);
    const unsigned required[] = {1,2,3,5,9,11};
    unsigned lost = 0;
    for (unsigned i = 0; i < 6; ++i) {
        CHECK(aston_x70_endpoint(&l, required[i]));
        if (qcom_qrtr_find_remote(&old, required[i]) < 0) lost++;
    }
    printf("PASS PJE110 replay: %u/%u services, all six endpoints, default table lost %u endpoints\n", l.router.remote_count, count, lost);
}

int main(int argc, char **argv)
{
    test_parser(); test_router(); test_firmware(); test_survey(); test_link(); test_credit(0); test_credit(1);
    if (argc == 2 && !strcmp(argv[1], "--replay")) replay();
    printf("PASS Aston X70 control, GLINK, SMEM and firmware: %u checks\n", checks);
    return 0;
}
