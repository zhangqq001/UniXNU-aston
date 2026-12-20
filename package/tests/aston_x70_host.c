// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../AstonX70Link.h"
#include "../AstonX70Edge.h"
#include "../AstonX70Memory.h"
#include "../AstonX70Power.h"
#include "../AstonX70Data.h"
#include "../AstonX70Scm.h"
#include "../QcomQmp.h"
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

static unsigned compact(uint8_t *p, const uint8_t *v1, unsigned n, unsigned options)
{
    CHECK(n >= 32 && n <= 240 && options <= 255);
    p[0] = 3; p[1] = v1[4]; p[2] = v1[16]; p[3] = (uint8_t)options;
    memcpy(p + 4, v1 + 20, 4);
    memcpy(p + 8, v1 + 8, 2); memcpy(p + 10, v1 + 12, 2);
    memcpy(p + 12, v1 + 24, 2); memcpy(p + 14, v1 + 28, 2);
    memset(p + 16, 0xa5, options);
    memcpy(p + 16 + options, v1 + 32, n - 32);
    return n - 16 + options;
}

static void test_compact(void)
{
    AstonX70Control l;
    uint8_t scratch[514] = {0}, *p = scratch + 1, v1[256], data[128];
    CHECK(!aston_x70_open(&l, sink, NULL, 0x4000));
    unsigned n = compact(p, v1, ctrl(v1, 2, 0, 0, 0), 7);
    QcomQrtrFrame f;
    CHECK(qcom_qrtr_decode(p, n, 0, &f) < 0 && !f.data);
    for (unsigned m = 0; m < n; ++m) CHECK(aston_x70_feed(&l, p, m) == AstonX70Invalid);
    CHECK(!l.router.hello_received);
    p[14] = 0xff;  /* legacy control destination */
    CHECK(!aston_x70_feed(&l, p, n));
    for (unsigned i = 0; i < 3; ++i) {
        const unsigned service = aston_x70_service(i);
        n = compact(p, v1, ctrl(v1, 4, service, 1, i + 30), 255);
        CHECK(!aston_x70_feed(&l, p, n));
        CHECK(aston_x70_query(&l, i, 100) == AstonX70Waiting);
        unsigned body = response(data, i, l.transaction);
        unsigned length = frame(v1, 1, 30 + i, 0x4000, data, body);
        v1[16] = 1;
        n = compact(p, v1, length, i + 1);
        CHECK(aston_x70_feed(&l, p, n - 1) == AstonX70Invalid);
        CHECK(aston_x70_feed(&l, p, n + 1) == AstonX70Invalid);
        p[2] = 128;
        CHECK(aston_x70_feed(&l, p, n) == AstonX70Invalid);
        p[2] = 1; p[8] = 2;
        CHECK(aston_x70_feed(&l, p, n) == AstonX70Invalid);
        p[8] = 0; p[12] = 3;
        CHECK(aston_x70_feed(&l, p, n) == AstonX70Invalid);
        p[12] = 1;
        CHECK(aston_x70_poll(&l, 101) == AstonX70Waiting);
        CHECK(!aston_x70_feed(&l, p, n));
        CHECK(!aston_x70_poll(&l, 102) && l.router.resumes_sent == i + 1);
    }
    CHECK(l.status.valid == 7);
    n = compact(p, v1, ctrl(v1, 3, 0, 0, 0), 0);
    put32(p + 4, UINT32_MAX);
    CHECK(aston_x70_feed(&l, p, n) == AstonX70Invalid && l.status.valid == 7);
    put32(p + 4, 20);
    CHECK(!aston_x70_feed(&l, p, n) && !l.status.valid && !l.router.hello_received);
}

static void test_parser(void)
{
    uint8_t b[160], req[7];
    AstonX70Status status = {0};
    CHECK(aston_x70_request(AstonX70QueryCount, 1, req) == AstonX70Invalid);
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

static void test_radio_gets(void)
{
    AstonX70Control c;
    uint8_t b[256], req[7], compacted[256];
    const unsigned mode = AstonX70OperatingMode, sig = AstonX70SignalInfo;
    CHECK(aston_x70_service(mode) == 2 && aston_x70_service(sig) == 3 && AstonX70BasicCount == 3);
    CHECK(!aston_x70_request(mode, 0x3456, req) && !memcmp(req, (uint8_t[]){0,0x56,0x34,0x2d,0,0,0}, 7));
    CHECK(!aston_x70_request(sig, 0x3456, req) && !memcmp(req, (uint8_t[]){0,0x56,0x34,0x4f,0,0,0}, 7));
    CHECK(!aston_x70_open(&c, sink, NULL, 0x4000));
    CHECK(!aston_x70_feed(&c, b, ctrl(b, 2, 0, 0, 0)));
    CHECK(!aston_x70_feed(&c, b, ctrl(b, 4, 2, 1, 51)));
    CHECK(!aston_x70_feed(&c, b, ctrl(b, 4, 3, 1, 52)));
    CHECK(aston_x70_query(&c, mode, 1) == AstonX70Waiting);
    /* Error 74 with a spurious zero mode must never report online. */
    uint8_t m[] = {2,1,0,0x2d,0,11,0,2,4,0,1,0,74,0,1,1,0,0};
    CHECK(!aston_x70_feed(&c, b, frame(b, 1, 52, 0x4000, m, sizeof m)) && c.pending);
    CHECK(!aston_x70_feed(&c, b, frame(b, 1, 51, 0x4000, m, sizeof m)) && !c.pending);
    CHECK(c.result == AstonX70Rejected && c.protocol_error == AstonX70InfoUnavailable &&
          !c.status.valid && c.status.mode == AstonX70ModeUnknown);
    m[10] = m[12] = 0;
    for (unsigned v = 0; v <= 255; ++v) {
        m[17] = v;
        AstonX70Status s = {.mode = AstonX70ModeUnknown};
        int rc = aston_x70_reply(mode, 1, m, sizeof m, &s);
        if (v <= 7 || v == 255) CHECK(!rc && s.valid == (1u << mode) && s.mode == v);
        else CHECK(rc == AstonX70Invalid && !s.valid && s.mode == AstonX70ModeUnknown);
    }
    CHECK(aston_x70_query(&c, mode, 2) == AstonX70Waiting && !c.protocol_error);
    m[17] = 6; m[1] = 2;
    CHECK(!aston_x70_feed(&c, b, frame(b, 1, 51, 0x4000, m, sizeof m)));
    CHECK(!c.result && c.status.mode == AstonX70PersistentLowPower);
    CHECK(aston_x70_query(&c, sig, 3) == AstonX70Waiting);
    /* LTE RSRP -105, NR RSRP -82. Include an unrelated optional field. */
    uint8_t n[64] = {2,3,0,0x4f,0,27,0, 2,4,0,0,0,0,0,
                     0x17,4,0,0xae,0xff,9,0, 0x14,6,0,0xb0,0xf2,0x97,0xff,0x1e,0, 0x12,1,0,0x91};
    unsigned len = frame(b, 1, 52, 0x4000, n, 34);
    CHECK(!aston_x70_feed(&c, compacted, compact(compacted, b, len, 3)));
    CHECK(!c.result && c.status.signal_valid == 3 && c.status.lte_rsrp == -105 && c.status.nr_rsrp == -82);
    CHECK(c.status.valid == ((1u << mode) | (1u << sig)));
    AstonX70Status old = c.status;
    for (unsigned i = 0; i < 34; ++i)
        CHECK(aston_x70_reply(sig, 3, n, i, &c.status) == AstonX70Invalid);
    memcpy(n + 34, n + 14, 7); n[5] = 34;
    CHECK(aston_x70_reply(sig, 3, n, 41, &c.status) == AstonX70Invalid);
    CHECK(!memcmp(&old, &c.status, sizeof old));
    n[17] = 0; n[18] = 0x80; n[5] = 14;
    CHECK(!aston_x70_reply(sig, 3, n, 21, &c.status) && !c.status.signal_valid && !c.status.nr_rsrp);
    n[5] = 7;
    CHECK(!aston_x70_reply(sig, 3, n, 14, &c.status) && !c.status.signal_valid);
    n[5] = 27; n[17] = 0xae; n[18] = 0xff;
    CHECK(!aston_x70_reply(sig, 3, n, 34, &c.status) && c.status.signal_valid == 3);
    CHECK(!aston_x70_feed(&c, b, ctrl(b, 5, 3, 1, 52)));
    CHECK(!c.status.signal_valid && !c.status.nr_rsrp && !c.status.lte_rsrp && c.status.valid == (1u << mode));
    CHECK(!aston_x70_feed(&c, b, ctrl(b, 5, 2, 1, 51)));
    CHECK(c.status.mode == AstonX70ModeUnknown && !c.status.valid);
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

static void test_smem_bounds(void)
{
    uint32_t data[256] = {0}, saved[256], off = 0, bytes = 0;
    QcomSmem smem = {(volatile uint8_t *)data, sizeof data};
    QcomSmemPartition part = {64, 768, 64, 0, 1};
    uint32_t *p = data + part.offset / 4, *top = p + (part.size - part.cacheline) / 4;
    p[3] = 32;
    p[4] = part.size;
    CHECK(qcom_smem_alloc(&smem, &part, 428, UINT32_MAX) == QcomSmemNoSpace);
    CHECK(qcom_smem_alloc(&smem, &part, 428, UINT32_MAX - 7) == QcomSmemNoSpace);
    CHECK(qcom_smem_alloc(&smem, &part, 428, 0) == QcomSmemNoSpace);
    CHECK(!qcom_smem_alloc(&smem, &part, 428, 12));
    CHECK(p[3] == 64 && p[9] == 16 && p[10] == 4);
    p[4] -= 64 + 32;
    top[0] = 0xa5a5u | 480u << 16;
    top[1] = 32;
    CHECK(!qcom_smem_find(&smem, &part, 480, &off, &bytes));
    CHECK(off == part.offset + p[4] && bytes == 32);
    CHECK(qcom_smem_find(&smem, &part, 479, &off, &bytes) == QcomSmemMissing);
    /* A failed traversal must leave both lists and their free cursors intact. */
    const uint32_t bad[][2] = {{3, 0}, {3, 36}, {3, 65}, {3, 700}, {3, UINT32_MAX},
        {4, 32}, {4, 671}, {4, 676}, {4, 764}, {4, 772}, {4, UINT32_MAX},
        {9, UINT32_MAX}, {9, 18}, {10, 17}, {10, 4u << 16}, {10, 0xffff0000u},
        {177, 31}, {177, 36}, {177, UINT32_MAX}, {178, 33}};
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; ++i) {
        uint32_t *field = p + bad[i][0], before = *field;
        *field = bad[i][1];
        memcpy(saved, data, sizeof data);
        CHECK(qcom_smem_find(&smem, &part, 479, &off, &bytes) == QcomSmemCorrupt);
        CHECK(qcom_smem_alloc(&smem, &part, 479, 8) == QcomSmemCorrupt);
        CHECK(!memcmp(saved, data, sizeof data));
        *field = before;
    }
    CHECK(qcom_smem_find(&smem, &part, 480, NULL, &bytes) == QcomSmemBadPartition);
    ++smem.base;
    CHECK(qcom_smem_find(&smem, &part, 428, &off, &bytes) == QcomSmemBadPartition);
    --smem.base;
    part.offset = 0xffffffc0;
    CHECK(qcom_smem_find(&smem, &part, 428, &off, &bytes) == QcomSmemBadPartition);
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
    uint8_t goodbye[512];
    CHECK(!qcom_glink_send(&peer, pc, goodbye, compact(goodbye, p, ctrl(p, 3, 0, 0, 0), 4)));
    cycle(&l, &peer, 16011);
    CHECK(!l.control.status.valid && !l.control.router.remote_count && l.resets == 1);
    CHECK(!l.scan.active && l.scan.result == AstonX70Changed && aston_x70_sample(&l, 16011) == AstonX70NoEndpoint);
    aston_x70_detach(&l);
    CHECK(!l.up && !l.glink && !l.channel);
}

static void edge_ring(void *ctx, uint32_t client, uint32_t signal)
{
    unsigned *counts = ctx;
    CHECK(client == 2 && (signal == 0 || signal == 2));
    ++counts[signal];
}
/* One owner and one simulated peer. The local numeric replay supplies only
 * service advertisements. File contents, QMI replies and IP are generated. */
static void exchange(AstonX70Edge *e, QcomGlink *peer, QcomGlinkChannel *pc, const uint8_t *p, unsigned n)
{
    if (n) CHECK(!qcom_glink_send(peer, pc, p, n));
    CHECK(!aston_x70_edge_pump(e, 314));
    CHECK(qcom_glink_poll(peer) >= 0);
}

static void session(AstonX70Edge *e, QcomGlink *peer, QcomGlinkChannel *pc, const QcomQrtrServer *map, unsigned count)
{
    uint8_t p[256], data[128];
    AstonX70Control *c = &e->link.control;
    CHECK(!aston_x70_edge_pump(e, 313) && e->phase == AstonX70EdgeLive);
    CHECK(qcom_glink_poll(peer) >= 0);
    CHECK(read32(peer_last+36) == 14 && read32(peer_last+48) == AstonX70RmtfsPort);
    CHECK(!c->router.remote_count && !c->pending);
    /* Wait for UIM while the peer opens its first file and reads one sector. */
    CHECK(aston_x70_sample(&e->link,314) == AstonX70Waiting && !c->pending);
    uint8_t open[] = {0,1,0,1,0,18,0,1,15,0,'/','b','o','o','t','/','m','o','d','e','m','_','f','s','1'};
    uint8_t alloc[] = {0,2,0,4,0,14,0,1,4,0,1,0,0,0,2,4,0,0,0,0x28,0};
    uint8_t get[] = {0,3,0,3,0,31,0,1,4,0,1,0,0,0,2,1,0,0,3,13,0,1,0,0,0,0,0,0,0,0,1,0,0,0,4,1,0,0};
    uint8_t *requests[] = {open,alloc,get};
    unsigned lengths[] = {sizeof open,sizeof alloc,sizeof get};
    for (unsigned i=0;i<3;++i) {
        if (i == 2) put32(get+26,read32(peer_last+49));
        unsigned n = frame(p,1,7,AstonX70RmtfsPort,requests[i],lengths[i]);
        exchange(e,peer,pc,p,n);
        CHECK(read32(peer_last+12) == AstonX70RmtfsPort && read32(peer_last+28) == 7);
        CHECK(peer_last[32] == 2 && peer_last[33] == i+1 && !read32(peer_last+42));
    }
    CHECK(e->link.rmtfs->read_sectors == 1 && e->link.rmtfs->ram.window.bytes[511] == 0x7b);
    for (unsigned i=0;i<count;++i) {
        unsigned n = ctrl(p,4,map[i].service,map[i].instance,map[i].port);
        exchange(e,peer,pc,p,n);
    }
    CHECK(c->router.remote_count == count && !c->router.remote_dropped);
    for (unsigned i=0;i<AstonX70QueryCount;++i) {
        if (i >= AstonX70BasicCount) {
            CHECK(!e->link.scan.active);
            CHECK(aston_x70_query(c,i,314) == AstonX70Waiting);
            exchange(e,peer,pc,NULL,0);
        }
        const QcomQrtrServer *s = aston_x70_endpoint(c,aston_x70_service(i));
        CHECK(s && c->pending && c->query == i && read32(peer_last+28) == s->port);
        CHECK(!aston_x70_request(i,c->transaction,data) && !memcmp(data,peer_last+32,7));
        unsigned bytes;
        if (i < AstonX70BasicCount) bytes = response(data,i,c->transaction);
        else {
            static const uint8_t mode[] = {1,1,0,0};
            static const uint8_t signal[] = {0x17,4,0,0xaa,0xff,0,0};
            static const uint8_t format[] = {16,1,0,0,17,4,0,2,0,0,0,18,4,0,9,0,0,0,19,4,0,9,0,0,0,
                21,4,0,63,0,0,0,22,4,0,0x4c,0xfd,0,0,23,4,0,32,0,0,0,24,4,0,0,0x40,0,0};
            const uint8_t *items[] = {mode,signal,format};
            unsigned sizes[] = {sizeof mode,sizeof signal,sizeof format}, j = i - AstonX70BasicCount;
            bytes = 14 + sizes[j];
            data[0] = 2; data[5] = bytes-7;
            memcpy(data+7,(uint8_t[]){2,4,0,0,0,0,0},7);
            memcpy(data+14,items[j],sizes[j]);
        }
        exchange(e,peer,pc,p,frame(p,1,s->port,AstonX70ClientPort,data,bytes));
        CHECK(c->status.valid & (1u<<i));
    }
    CHECK(c->status.valid == 63 && c->status.mode == 0 && c->status.nr_rsrp == -86 &&
          c->status.registration == 1 && c->status.packet_attach == 1 && c->status.packet_status == 2);
    const AstonX70Route routes[4] = {{1500,7,1}};
    uint8_t ip[40] = {0x60};
    CHECK(aston_x70_encode(c,routes,0,ip,sizeof ip,p,sizeof p) == 48);
    /* Re-sampling SIM status must not silently discard the live WDA format. */
    CHECK(aston_x70_sample(&e->link,314) == AstonX70Waiting);
    CHECK(c->status.valid == 56 && !c->status.card_count && !c->status.registration &&
          !c->status.packet_status && c->status.mode == AstonX70Online && c->status.nr_rsrp == -86);
    AstonX70Batch batch;
    CHECK(!aston_x70_split(c,routes,p,48,&batch) && batch.count == 1 && batch.packets[0].version == 6);
    CHECK(!e->link.bad && !e->link.refused && !e->link.rmtfs->lost);
}

static void test_edge(unsigned scenario, const QcomQrtrServer *map, unsigned count)
{
    static uint32_t words[0x40000 / 4], before[0x40000 / 4];
    static uint8_t buffers[AstonX70IntentBytes * AstonX70Intents], remote[512 * 10];
    static AstonX70Edge e, other;
    static QcomGlink peer;
    memset(&e, 0, sizeof e); memset(&other, 0, sizeof other);
    memset(words, 0, sizeof words);
    QcomSmem s = {(volatile uint8_t *)words, sizeof words};
    uint32_t *toc = words + (sizeof words - 4096) / 4, *p = words + 0x1000/4;
    toc[0] = 0x434f5424; toc[1] = 1; toc[2] = 2;
    toc[8] = 0x1000; toc[9] = 0x18000; toc[11] = 1; toc[12] = 64;
    p[0] = 0x54525024; p[1] = 1; p[2] = p[4] = 0x18000; p[3] = 32;
    uint32_t *audio = words + 0x20000/4;
    toc[20] = 0x20000; toc[21] = 0x10000; toc[23] = 2; toc[24] = 64;
    memset(audio, 0x45, 0x10000);
    audio[0] = 0x54525024; audio[1] = 2; audio[2] = audio[4] = 0x10000; audio[3] = 32;
    uint8_t sentinel[0x10000]; memcpy(sentinel, audio, sizeof sentinel);
    unsigned bells[3] = {0};
    CHECK(aston_x70_edge_prepare(&e, &s, buffers, sizeof buffers-1, edge_ring, bells) == AstonX70Invalid);
    CHECK(aston_x70_edge_start(&e, 0) == AstonX70Invalid && !bells[2]);
    p[4] = 256;
    memcpy(before, words, sizeof words);
    CHECK(aston_x70_edge_prepare(&e, &s, buffers, sizeof buffers, edge_ring, bells) == AstonX70Invalid);
    CHECK(!memcmp(before, words, sizeof words));
    p[4] = p[2];
    CHECK(!aston_x70_edge_prepare(&e, &s, buffers, sizeof buffers, edge_ring, bells));
    static uint8_t shared[AstonX70RmtfsWindow], copies[4][512];
    static AstonX70Rmtfs files;
    if (map) {
        AstonX70RmtfsRam ram = {.window={shared,sizeof shared},.bus_address=0x10000000};
        for (unsigned i=0;i<4;++i) ram.files[i] = (AstonX70RmtfsSpan){copies[i],512};
        copies[0][511] = 0x7b;
        CHECK(!aston_x70_serve_ram(&e.link,&files,&ram));
    }
    CHECK(!bells[0] && !bells[2] && e.phase == AstonX70EdgePrepared && !e.glink.rx.data);
    CHECK(!qcom_smp2p_check_in(e.smp.out, 1, 0));
    QcomSmp2p view = {.in = e.smp.out};
    CHECK(qcom_smp2p_find_in(&view, "master-kernel") == 0 && qcom_smp2p_find_in(&view, "ipa") == 1);
    memcpy(before, words, sizeof words);
    CHECK(aston_x70_edge_prepare(&other, &s, buffers, sizeof buffers, edge_ring, bells) == AstonX70Busy);
    CHECK(!memcmp(before, words, sizeof words));
    CHECK(!aston_x70_edge_start(&e, 100) && bells[2] == 1);
    CHECK(aston_x70_edge_start(&e, 200) == AstonX70Invalid);
    CHECK(aston_x70_edge_pump(&e, 300) == AstonX70Waiting && !bells[0]);
    if (scenario == 1) {
        CHECK(aston_x70_edge_pump(&e, 30100) == AstonX70Timeout);
        CHECK(e.phase == AstonX70EdgeStopped && !e.link.glink);
        CHECK(!memcmp(before, words, sizeof words));
        return;
    }
    uint32_t at, n;
    CHECK(!qcom_smem_alloc(&s, &e.part, AstonX70Inbound, QCOM_SMP2P_ITEM_BYTES));
    CHECK(!qcom_smem_find(&s, &e.part, AstonX70Inbound, &at, &n));
    CHECK(aston_x70_edge_pump(&e, 301) == AstonX70Waiting);
    QcomSmp2p mss;
    qcom_smp2p_init_out(&mss, words + at / 4, 1, 0);
    CHECK(qcom_smp2p_add_entry(&mss, "slave-kernel") == 0);
    CHECK(qcom_smp2p_update(&mss, 0, 0xff, AstonX70Handover));
    CHECK(aston_x70_edge_pump(&e, 302) == AstonX70Waiting && !e.ready_seen && e.handover_seen);
    CHECK(qcom_smp2p_update(&mss, 0, 0xff, AstonX70Ready));
    CHECK(aston_x70_edge_pump(&e, 303) == AstonX70Waiting && e.ready_seen && !bells[0]);
    CHECK(!qcom_smem_alloc(&s, &e.part, AstonX70Rx, AstonX70FifoBytes));
    CHECK(!qcom_smem_find(&s, &e.part, AstonX70Rx, &at, &n));
    volatile uint32_t *d = words + e.desc_offset / 4;
    QcomGlinkFifo tx = {d+3,d+2,s.base+at,n}, rx = {d+1,d,s.base+e.tx_offset,AstonX70FifoBytes};
    qcom_glink_init(&peer, tx, rx, NULL, NULL);
    QcomGlinkClient client = {NULL, peer_rx};
    QcomGlinkChannel *pc = qcom_glink_channel(&peer, "IPCRTR", 512, 10, remote, &client, NULL, 1);
    CHECK(pc);
    for (unsigned i = 0; i < 8; ++i) {
        CHECK(qcom_glink_poll(&peer) >= 0);
        CHECK(aston_x70_edge_pump(&e, 305 + i) == AstonX70Waiting);
    }
    CHECK(pc->up && e.link.up && bells[0] && e.rx_offset == at && e.rx_bytes == n);
    uint8_t pdu[256];
    CHECK(!qcom_glink_send(&peer, pc, pdu, ctrl(pdu, 2, 0, 0, 0)));
    if (map) session(&e,&peer,pc,map,count);
    else {
        CHECK(!qcom_glink_send(&peer, pc, pdu, ctrl(pdu, 4, 11, 1, 90)));
        CHECK(!aston_x70_edge_pump(&e, 313) && e.phase == AstonX70EdgeLive);
        CHECK(aston_x70_sample(&e.link, 314) == AstonX70Waiting);
    }
    CHECK(!aston_x70_edge_pump(&e, 314) && e.link.control.pending);
    if (scenario == 2) mss.out[4] |= QCOM_SMP2P_FLAG_RESTART_DONE;
    else if (scenario == 3) d[3] = n;
    else CHECK(qcom_smp2p_update(&mss, 0, 0xff, AstonX70Fatal));
    memcpy(before, words, sizeof words);
    int expected = scenario == 2 ? AstonX70Changed : scenario == 3 ? AstonX70Invalid : AstonX70Transport;
    CHECK(aston_x70_edge_pump(&e, 315) == expected && e.phase == AstonX70EdgeStopped);
    CHECK(!e.link.control.pending && !e.link.scan.active && !e.link.up && !e.ring);
    if (map) CHECK(!files.router && !files.opened && !files.client && !e.link.control.status.valid);
    CHECK(aston_x70_edge_pump(&e, 316) == AstonX70Invalid);
    aston_x70_edge_stop(&e);
    CHECK(!memcmp(before, words, sizeof words) && !memcmp(sentinel, audio, sizeof sentinel));
}

static void put16(uint8_t *p, uint16_t x) {p[0] = (uint8_t)x; p[1] = (uint8_t)(x >> 8);}
static void test_power(void)
{
    uint8_t db[1024] = {0}, saved[1024];
    const uint16_t steps[] = {0, 16, 48, 64, 128, 192, 256, 320, 384, 416};
    const char *names[] = {"cx.lvl", "mss.lvl", "lcx.lvl", "lmx.lvl"};
    put32(db, 1); put32(db + 4, QCOM_CMD_DB_MAGIC);
    put16(db + 8, 3); put16(db + 12, 256); put16(db + 14, 4);
    for (unsigned i = 0; i < 4; ++i) {
        uint8_t *entry = db + 144 + i * 24, *aux = db + 400 + i * 32;
        memcpy(entry, names[i], strlen(names[i]));
        put32(entry + 16, 0x30000 + i * 16);
        put16(entry + 20, 32); put16(entry + 22, i * 32);
        for (unsigned j = 0; j < sizeof steps / sizeof steps[0]; ++j) put16(aux + 2*j, steps[j]);
    }
    memcpy(saved, db, sizeof db);
    AstonX70Power p = {0};
    CHECK(!aston_x70_power_lookup(db, sizeof db, &p));
    CHECK(!memcmp(saved, db, sizeof db));
    CHECK(p.levels[0] == 384 && p.levels[1] == 320 && p.indices[0] == 8 && p.indices[1] == 7);
    CHECK(p.addresses[0] == 0x30000 && p.addresses[1] == 0x30010);
    QcomRpmhWrite writes[12] = {0}, blank[12] = {0};
    CHECK(aston_x70_owner_flags(6, 1, QcomQmpOpen, 1) == AstonX70OwnerMask);
    CHECK(aston_x70_owner_flags(UINT32_MAX, 1, QcomQmpOpen, 1) == 12);
    CHECK(aston_x70_owner_flags(7, 1, QcomQmpOpen, 1) == 12);
    CHECK(aston_x70_owner_flags(2, 1, QcomQmpOpen, 1) == 29);
    CHECK(aston_x70_owner_flags(6, 0, QcomQmpOpen, 1) == 29);
    CHECK(aston_x70_owner_flags(6, 1, QcomQmpSending, 1) == 27);
    CHECK(aston_x70_owner_flags(6, 1, QcomQmpOpen, 0) == 23);
    for (unsigned i = 0; i < 64; ++i) {
        if (i == AstonX70OwnerMask) continue;
        CHECK(aston_x70_power_request(&p, i, 0x30000, writes, 12) == AstonX70PowerOwner);
        CHECK(!memcmp(blank, writes, sizeof writes));
    }
    CHECK(aston_x70_power_request(&p, AstonX70OwnerMask, 0x30000, writes, 11) == AstonX70PowerCapacity);
    CHECK(!memcmp(blank, writes, sizeof writes));
    CHECK(aston_x70_power_request(&p, AstonX70OwnerMask, 0, writes, 12) == AstonX70PowerOwner);
    for (unsigned v = 2; v <= 3; ++v) {
        const uint32_t drv_id = v << 16;
        const QcomRscLayout l = qcom_rsc_layout(drv_id);
        CHECK(aston_x70_power_request(&p, AstonX70OwnerMask, drv_id, writes, 12) == 12);
        CHECK(writes[1].offset == l.irq_clear && writes[1].value == 2);
        CHECK(writes[3].value == 0x30000 && writes[4].value == 8);
        CHECK(writes[6].value == 0x30010 && writes[7].value == 7);
        for (unsigned i = 0; i < 12; ++i)
            if (i != 1) CHECK(writes[i].offset >= l.tcs_stride && writes[i].offset < 2 * l.tcs_stride);
    }
    memcpy(writes, blank, sizeof writes);
    put16(db + 432 + 14, 352);
    CHECK(aston_x70_power_lookup(db, sizeof db, &p) == AstonX70PowerNotExact && p.levels[1] == 352);
    CHECK(aston_x70_power_request(&p, 31, 0x30000, writes, 12) == AstonX70PowerLevel);
    CHECK(!memcmp(writes, blank, sizeof writes));
    memcpy(db, saved, sizeof db);
    put16(db + 144 + 20, 16);
    CHECK(aston_x70_power_lookup(db, sizeof db, &p) == AstonX70PowerLevel && !p.addresses[0]);
    memcpy(db, saved, sizeof db);
    put16(db + 432 + 8, 32);
    CHECK(aston_x70_power_lookup(db, sizeof db, &p) == AstonX70PowerLevel);
    memcpy(db, saved, sizeof db);
    put32(db + 144 + 16, 0x30030);
    CHECK(aston_x70_power_lookup(db, sizeof db, &p) == AstonX70PowerAddress);
    put32(db + 144 + 16, 0x40010);
    CHECK(aston_x70_power_lookup(db, sizeof db, &p) == AstonX70PowerAddress);
    memcpy(db, saved, sizeof db);
    db[144 + 24] = 'y';
    CHECK(aston_x70_power_lookup(db, sizeof db, &p) == AstonX70PowerDb);
    for (unsigned size = 0; size < 528; ++size)
        CHECK(aston_x70_power_lookup(saved, size, &p) == AstonX70PowerDb && !p.indices[0] && !p.indices[1]);
}

static void test_memory(void)
{
    uint64_t runs[128] = {0xccf80000, 0x07d80000, 0x280000000ull, 0x8000000};
    uint64_t keep[4] = {0xd0000000, 65536, 0xd1000000, 4194304};
    const uint64_t base = UINT64_C(0x100000000), bytes = UINT64_C(0x130000000);
    AstonX70Memory m;
#define INSPECT() aston_x70_memory(runs, sizeof runs, keep, sizeof keep, base, bytes, 3, &m)
    CHECK(INSPECT() == 0 && m.ranges == 2 && m.low_ranges == 1 && m.low_bytes == 0x07d80000 &&
          m.matched == AstonX70PoolBytes && m.kept == 1 && m.policy == 3);
    CHECK(aston_x70_memory(runs, sizeof runs - 1, keep, sizeof keep, base, bytes, 3, &m) == AstonX70MapMalformed);
    CHECK(!m.matched);
    CHECK(aston_x70_memory(NULL, 0, keep, sizeof keep, base, bytes, 3, &m) == AstonX70NoMap);
    CHECK(aston_x70_memory(runs, sizeof runs, keep, 16, base, bytes, 3, &m) == AstonX70NotKept);
    CHECK(aston_x70_memory(runs, sizeof runs, keep, sizeof keep, base, bytes, 1, &m) == AstonX70MapPolicy);
    CHECK(aston_x70_memory(runs, sizeof runs, keep, sizeof keep, 0xd0000000, 0x2000000, 3, &m) == AstonX70KernelOverlap);
    CHECK(aston_x70_memory(runs, sizeof runs, keep, sizeof keep, UINT64_MAX, 2, 3, &m) == AstonX70MapMalformed);
    keep[3] = 0x300000;
    CHECK(INSPECT() == AstonX70NotKept);
    keep[3] = 4194304;
    runs[0] = 0xd1000000; runs[1] = 4194304;
    CHECK(INSPECT() == 0);
    runs[0] += 65536;
    CHECK(INSPECT() == AstonX70NotFree && !m.matched);
    runs[0] -= 65536; runs[1] -= 65536;
    CHECK(INSPECT() == AstonX70NotFree && !m.matched);
    runs[1] += 65536; runs[2] = 0xd1300000;
    CHECK(INSPECT() == AstonX70MapMalformed && !m.matched);
    runs[2] = base;
    CHECK(INSPECT() == AstonX70KernelOverlap && !m.matched);
    runs[2] = 0xffffffffffff0000ULL;
    CHECK(INSPECT() == AstonX70MapMalformed && !m.matched);
    runs[2] = runs[3] = 0; runs[4] = 0xd2000000; runs[5] = 0x300000;
    CHECK(INSPECT() == AstonX70MapMalformed && !m.matched);
    memset(runs, 0, sizeof runs);
    CHECK(INSPECT() == AstonX70NoMap && !m.matched);
    runs[0] = 0xd1000000; runs[1] = 0x480000;
    uint8_t unaligned[sizeof runs + 1];
    memcpy(unaligned + 1, runs, sizeof runs);
    CHECK(!aston_x70_memory(unaligned + 1, sizeof runs, keep, sizeof keep, base, bytes, 3, &m));
#undef INSPECT
}

static void replay(void)
{
    AstonX70Control l, small;
    QcomQrtr old;
    uint8_t p[64], v2[512];
    CHECK(!aston_x70_open(&l, sink, NULL, 0x4000));
    CHECK(!aston_x70_open(&small, sink, NULL, 0x4000));
    qcom_qrtr_init(&old, 1, sink, NULL);
    unsigned n = ctrl(p, 2, 0, 0, 0);
    CHECK(!aston_x70_feed(&l, p, n) && !qcom_qrtr_receive(&old, p, n));
    CHECK(!aston_x70_feed(&small, v2, compact(v2, p, n, 0)));
    unsigned service, version, instance, port, count = 0;
    while (scanf("%u%u%u%u", &service, &version, &instance, &port) == 4) {
        n = ctrl(p, 4, service, (instance << 8) | version, port);
        CHECK(!aston_x70_feed(&l, p, n) && !qcom_qrtr_receive(&old, p, n));
        CHECK(!aston_x70_feed(&small, v2, compact(v2, p, n, count % 7)));
        ++count;
    }
    CHECK(feof(stdin) && count > 32 && l.router.remote_count == count && !l.router.remote_dropped);
    CHECK(small.router.remote_count == count && !small.router.remote_dropped &&
          !memcmp(l.servers, small.servers, count * sizeof l.servers[0]));
    const unsigned required[] = {1,2,3,5,9,11};
    unsigned lost = 0;
    for (unsigned i = 0; i < 6; ++i) {
        CHECK(aston_x70_endpoint(&l, required[i]));
        if (qcom_qrtr_find_remote(&old, required[i]) < 0) lost++;
    }
    CHECK(aston_x70_endpoint(&l, AstonX70Wda) && aston_x70_endpoint(&small, AstonX70Wda));
    test_edge(4,l.servers,count);
    printf("PASS PJE110 replay: %u/%u services on both header formats, all six endpoints, default table lost %u endpoints\n",
           l.router.remote_count, count, lost);
}

static void test_edge_prealloc(void)
{
    static uint32_t words[0x40000 / 4];
    static uint8_t buffers[AstonX70IntentBytes * AstonX70Intents];
    static AstonX70Edge e;
    unsigned bells[3] = {0};
    QcomSmem s = {(volatile uint8_t *)words, sizeof words};
    QcomSmemPartition part;
    uint32_t *toc = words + (sizeof words - 4096) / 4, *p = words + 0x1000 / 4;
    const uint32_t sizes[2] = {16384, 32768};
    for (unsigned k = 0; k < 2; ++k) {
        memset(words, 0, sizeof words);
        memset(&e, 0, sizeof e);
        toc[0] = 0x434f5424; toc[1] = 1; toc[2] = 1;
        toc[8] = 0x1000; toc[9] = 0x18000; toc[11] = 1; toc[12] = 64;
        p[0] = 0x54525024; p[1] = 1; p[2] = p[4] = 0x18000; p[3] = 32;
        CHECK(!qcom_smem_partition(&s, QCOM_SMEM_HOST_APPS, AstonX70Peer, &part));
        CHECK(!qcom_smem_alloc(&s, &part, AstonX70Desc, AstonX70DescriptorBytes));
        CHECK(!qcom_smem_alloc(&s, &part, AstonX70Tx, sizes[k]));
        uint32_t doff = 0, dsz = 0;
        CHECK(!qcom_smem_find(&s, &part, AstonX70Desc, &doff, &dsz));
        /* Stale descriptor words must be cleared when reusing the preallocated pair. */
        qcom_smem_write32(&s, doff, 123);
        qcom_smem_write32(&s, doff + 4, 456);
        qcom_smem_write32(&s, doff + 8, 789);
        qcom_smem_write32(&s, doff + 12, 321);
        CHECK(!aston_x70_edge_prepare(&e, &s, buffers, sizeof buffers, edge_ring, bells));
        CHECK(e.tx_bytes == sizes[k] && e.glink.tx.length == sizes[k]);
        CHECK(qcom_smem_read32(&s, doff) == 0 && qcom_smem_read32(&s, doff + 4) == 0 &&
              qcom_smem_read32(&s, doff + 8) == 0 && qcom_smem_read32(&s, doff + 12) == 0);
        aston_x70_edge_stop(&e);
    }
    /* Forbidden preexisting items (435, 428, 480) must still return Busy. */
    const uint16_t forbidden[3] = {AstonX70Inbound, AstonX70Outbound, AstonX70Rx};
    for (unsigned i = 0; i < 3; ++i) {
        memset(words, 0, sizeof words);
        memset(&e, 0, sizeof e);
        toc[0] = 0x434f5424; toc[1] = 1; toc[2] = 1;
        toc[8] = 0x1000; toc[9] = 0x18000; toc[11] = 1; toc[12] = 64;
        p[0] = 0x54525024; p[1] = 1; p[2] = p[4] = 0x18000; p[3] = 32;
        CHECK(!qcom_smem_partition(&s, QCOM_SMEM_HOST_APPS, AstonX70Peer, &part));
        CHECK(!qcom_smem_alloc(&s, &part, AstonX70Desc, AstonX70DescriptorBytes));
        CHECK(!qcom_smem_alloc(&s, &part, AstonX70Tx, 16384));
        CHECK(!qcom_smem_alloc(&s, &part, forbidden[i], QCOM_SMP2P_ITEM_BYTES));
        CHECK(aston_x70_edge_prepare(&e, &s, buffers, sizeof buffers, edge_ring, bells) == AstonX70Busy);
    }
    /* 478 without 479 must fail with Busy; wrong 478 size must fail with Invalid. */
    memset(words, 0, sizeof words);
    memset(&e, 0, sizeof e);
    toc[0] = 0x434f5424; toc[1] = 1; toc[2] = 1;
    toc[8] = 0x1000; toc[9] = 0x18000; toc[11] = 1; toc[12] = 64;
    p[0] = 0x54525024; p[1] = 1; p[2] = p[4] = 0x18000; p[3] = 32;
    CHECK(!qcom_smem_partition(&s, QCOM_SMEM_HOST_APPS, AstonX70Peer, &part));
    CHECK(!qcom_smem_alloc(&s, &part, AstonX70Desc, AstonX70DescriptorBytes));
    CHECK(aston_x70_edge_prepare(&e, &s, buffers, sizeof buffers, edge_ring, bells) == AstonX70Busy);
    memset(words, 0, sizeof words);
    memset(&e, 0, sizeof e);
    toc[0] = 0x434f5424; toc[1] = 1; toc[2] = 1;
    toc[8] = 0x1000; toc[9] = 0x18000; toc[11] = 1; toc[12] = 64;
    p[0] = 0x54525024; p[1] = 1; p[2] = p[4] = 0x18000; p[3] = 32;
    CHECK(!qcom_smem_partition(&s, QCOM_SMEM_HOST_APPS, AstonX70Peer, &part));
    CHECK(!qcom_smem_alloc(&s, &part, AstonX70Desc, 16));
    CHECK(!qcom_smem_alloc(&s, &part, AstonX70Tx, 16384));
    CHECK(aston_x70_edge_prepare(&e, &s, buffers, sizeof buffers, edge_ring, bells) == AstonX70Invalid);
}

static uint64_t read64(const uint8_t *p)
{
    uint64_t v = 0;
    for (unsigned i = 0; i < 8; ++i) v |= (uint64_t)p[i] << (8 * i);
    return v;
}

static void test_scm(void)
{
    uint8_t blk[ASTON_X70_SCM_BLOCK_BYTES];
    AstonX70ScmCall call;
    memset(blk, 0xaa, sizeof blk);
    CHECK(!aston_x70_scm_assign_dsm(blk, sizeof blk, 0xd1010000ULL, &call));
    CHECK(call.function == 0x42000c16u && call.arginfo == 0x1117u);
    CHECK(call.x2 == 0xd1010040ULL && call.x3 == 16u && call.x4 == 0xd1010000ULL && call.x5 == 0xd1010100ULL);
    CHECK(read32(blk + 0) == ASTON_X70_VMID_HLOS);
    CHECK(read64(blk + 64) == AstonX70DsmBase && read64(blk + 72) == AstonX70DsmSize);
    CHECK(read32(blk + 128) == ASTON_X70_VMID_MSS_MSA && read32(blk + 132) == ASTON_X70_PERM_RW);
    CHECK(read64(blk + 256) == 4 && read64(blk + 264) == 0xd1010080ULL && read64(blk + 272) == 24);
    for (unsigned i = 280; i < sizeof blk; ++i) CHECK(blk[i] == 0);

    CHECK(!aston_x70_scm_assign_rmtfs(blk, sizeof blk, 0xd1010000ULL, 0xd1080000ULL, &call));
    CHECK(read64(blk + 64) == 0xd1080000ULL && read64(blk + 72) == AstonX70RmtfsWindow);
    CHECK(read32(blk + 128) == ASTON_X70_VMID_HLOS && read32(blk + 132) == ASTON_X70_PERM_RW);
    CHECK(read32(blk + 152) == ASTON_X70_VMID_MSS_MSA && read32(blk + 156) == ASTON_X70_PERM_RW);
    CHECK(read64(blk + 256) == 4 && read64(blk + 264) == 0xd1010080ULL && read64(blk + 272) == 48);

    CHECK(aston_x70_scm_assign_dsm(blk, sizeof blk - 1, 0xd1010000ULL, &call) < 0);
    CHECK(aston_x70_scm_assign_dsm(blk, sizeof blk, 0xd1010020ULL, &call) < 0);
    CHECK(aston_x70_scm_assign_dsm(blk, sizeof blk, 0x100000000ULL, &call) < 0);
    CHECK(aston_x70_scm_assign_rmtfs(blk, sizeof blk, 0xd1010000ULL, 0xd0ff0000ULL, &call) < 0);
    CHECK(aston_x70_scm_assign_rmtfs(blk, sizeof blk, 0xd1010000ULL, 0xd1200000ULL, &call) < 0);
}

int main(int argc, char **argv)
{
    test_parser(); test_router(); test_firmware(); test_survey(); test_link(); test_credit(0); test_credit(1);
    for (unsigned i = 0; i < 4; ++i) test_edge(i,NULL,0);
    const QcomQrtrServer demo[] = {{1,1,0,40},{2,1,0,41},{3,1,0,42},{11,1,0,43},{26,1,0,44}};
    test_edge(4,demo,sizeof demo/sizeof demo[0]);
    test_edge_prealloc();
    test_scm();
    test_memory();
    test_power();
    test_radio_gets();
    test_compact();
    test_smem_bounds();
    if (argc == 2 && !strcmp(argv[1], "--replay")) replay();
    printf("PASS Aston X70 control, GLINK, SMEM and firmware: %u checks\n", checks);
    return 0;
}
