// SPDX-License-Identifier: BSD-2-Clause-Patent
/* No firmware, file system or device access. Two GLINK peers exchange
 * complete QRTR frames, including a full 255-entry request, multi-peer
 * clients, optional OEM NV partitions, trailing-NUL paths, optional TLVs,
 * shared ALLOC_BUFF, relative/absolute iovec offsets, and RAM-only force_sync. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../AstonX70Link.h"

static unsigned checks;
#define CHECK(x) do { if (!(x)) {fprintf(stderr, "line %d: %s\n", __LINE__, #x); exit(1);} ++checks; } while (0)
enum {Bytes = AstonX70RmtfsWindow, Block = 512, Peer = 941, Peer2 = 942, Port = AstonX70RmtfsPort};
/* The last sector ends at 2^32. This token points to no physical device. */
static const uint32_t token = UINT32_MAX - Bytes + 1;
static uint8_t files[AstonX70RmtfsFiles][Bytes + 2], scratch[Bytes + 2], received[512];
static uint8_t a[16384], b[16384], rx[17408*10], remote[512*10];
static QcomGlink apps, peer;
static QcomGlinkChannel *channel;
static AstonX70Link link;
static AstonX70Rmtfs fs;
static AstonX70RmtfsRam ram;
static uint32_t indices[4], replies, announcements, resumes, txn = 0x7865;

static void put(uint8_t *p, uint32_t v)
{
    for (unsigned i = 0; i < 4; ++i) p[i] = (uint8_t)(v >> (i * 8));
}
static uint32_t get(const uint8_t *p)
{
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static void reply(void *ctx, QcomGlinkChannel *c, const uint8_t *p, uint32_t n)
{
    (void)ctx;
    CHECK(c == channel && n >= 32 && n <= sizeof received && get(p) == 1 && get(p + 8) == 1);
    CHECK(n == 32 + ((get(p + 20) + 3) & ~3u));
    if (get(p + 4) == QCOM_QRTR_NEW_SERVER) {
        CHECK(n == 52);
        if (get(p + 36) == 14) {
            CHECK(get(p + 40) == 1 && get(p + 44) == 1 && get(p + 48) == Port);
            ++announcements;
        }
    } else if (get(p + 4) == QCOM_QRTR_DATA) {
        CHECK(get(p + 12) == Port && !get(p + 24));
        memcpy(received, p, n);
        ++replies;
    } else if (get(p + 4) == QCOM_QRTR_RESUME_TX) {
        CHECK(get(p + 12) == Port && (get(p + 28) == Peer || get(p + 28) == Peer2) && get(p + 36) == 1 && get(p + 40) == Port);
        ++resumes;
    } else CHECK(get(p + 4) == QCOM_QRTR_HELLO);
}
static void pump(void)
{
    for (unsigned i = 0; i < 5; ++i) {
        CHECK(qcom_glink_poll(&peer) >= 0);
        CHECK(aston_x70_pump(&link, 32) >= 0);
    }
}
static void frame(uint32_t from, uint32_t type, uint32_t to, const uint8_t *p, unsigned n, int compact, int credit)
{
    uint8_t buf[4096] = {0};
    unsigned h = compact ? 16 : 32;
    CHECK(n <= sizeof buf - h);
    if (!compact) {
        put(buf, 1); put(buf + 4, type); put(buf + 12, from); put(buf + 16, credit);
        put(buf + 20, n); put(buf + 24, 1); put(buf + 28, to);
    } else {
        buf[0] = 3; buf[1] = type; buf[2] = credit;
        put(buf + 4, n); put(buf + 8, from << 16); put(buf + 12, 1u | to << 16);
    }
    memcpy(buf + h, p, n);
    CHECK(!qcom_glink_send(&peer, channel, buf, h + ((n + 3) & ~3u)));
}
static void control(unsigned type, unsigned node, unsigned port)
{
    uint8_t data[20] = {0};
    put(data, type); put(data + 4, node); put(data + 8, port);
    frame(QCOM_QRTR_PORT_CTRL, type, QCOM_QRTR_PORT_CTRL, data, sizeof data, 0, 0);
    pump();
}
static void setup(void)
{
    QcomGlinkFifo tx = {indices + 1, indices, a, sizeof a}, in = {indices + 3, indices + 2, b, sizeof b};
    qcom_glink_init(&apps, tx, in, NULL, NULL);
    qcom_glink_init(&peer, in, tx, NULL, NULL);
    CHECK(!aston_x70_attach(&link, &apps, rx, sizeof rx));
    ram.bus_address = token;
    ram.window = (AstonX70RmtfsSpan){scratch+1, Bytes};
    for (unsigned i = 0; i < AstonX70RmtfsFiles; ++i) {
        ram.files[i] = (AstonX70RmtfsSpan){files[i]+1, Bytes};
        files[i][0] = files[i][Bytes+1] = 0x75;
        memset(files[i]+1, 0x30+i, Bytes);
    }
    scratch[0] = scratch[Bytes+1] = 0x61;
    for (unsigned i = 0; i < 12; ++i) {
        AstonX70RmtfsRam test = ram;
        switch (i) {
        case 0: test.bus_address = 0; break;
        case 1: test.bus_address += 4096; break;
        case 2: --test.bus_address; break;
        case 3: test.files[2] = test.files[1]; break;
        case 4: test.files[3].bytes = scratch+33; break;
        case 5: test.window.length -= 512; break;
        case 6: test.files[0].bytes = rx; break;
        case 7: test.files[1].length = 0; break;
        case 8: test.window.bytes = (uint8_t *)&link; break;
        case 9: test.files[1].bytes = NULL; break;
        case 10: test.files[3].bytes = a; break;
        case 11: test.files[2].bytes = b; break;
        }
        CHECK(aston_x70_serve_ram(&link, &fs, &test) == AstonX70Invalid && !link.rmtfs);
    }
    /* Optional slots 4..5 may be absent ({NULL, 0}). */
    AstonX70RmtfsRam opt = ram;
    opt.files[4] = (AstonX70RmtfsSpan){NULL, 0};
    opt.files[5] = (AstonX70RmtfsSpan){NULL, 0};
    CHECK(!aston_x70_rmtfs_check(&fs, &opt, (AstonX70RmtfsSpan){(uint8_t *)&link, sizeof link}));
    CHECK(!aston_x70_serve_ram(&link, &fs, &ram));
    CHECK(aston_x70_serve_ram(&link, &fs, &ram) == AstonX70Busy);
    QcomGlinkClient client = {NULL, reply};
    channel = qcom_glink_channel(&peer, "IPCRTR", 512, 10, remote, &client, NULL, 1);
    CHECK(channel);
    pump();
    CHECK(channel->up && link.up && !announcements && link.control.router.local_count == 3);
    control(QCOM_QRTR_HELLO, 0, 0);
    CHECK(announcements == 1 && !fs.opened && !replies);
}

static uint8_t msg[3200];
static unsigned size;
static void start(uint8_t id)
{
    memset(msg, 0, sizeof msg);
    msg[3] = id;
    ++txn;
    msg[1] = txn; msg[2] = txn >> 8;
    size = 7;
}
static void tlv(uint8_t tag, const void *value, unsigned length)
{
    CHECK(size + 3 + length <= sizeof msg);
    msg[size++] = tag; msg[size++] = length; msg[size++] = length >> 8;
    memcpy(msg + size, value, length);
    size += length;
    msg[5] = size - 7; msg[6] = (size - 7) >> 8;
}
static void number(uint8_t tag, uint32_t value)
{
    uint8_t bytes[4]; put(bytes, value); tlv(tag, bytes, sizeof bytes);
}
static void io_addr(uint32_t id, unsigned write, int with_sync, uint8_t sync, unsigned count, unsigned n, uint32_t base)
{
    uint8_t entries[1+12*255], dir = write;
    CHECK(count <= 255);
    entries[0] = count;
    for (unsigned i = 0; i < count; ++i) {
        put(entries+1+12*i, i*n);
        put(entries+5+12*i, base + i*n*Block);
        put(entries+9+12*i, n);
    }
    start(3); number(1, id); tlv(2, &dir, 1); tlv(3, entries, 1 + 12*count);
    if (with_sync) tlv(4, &sync, 1);
}
static void io(uint32_t id, unsigned write, uint8_t sync, unsigned count, unsigned n)
{
    io_addr(id, write, 1, sync, count, n, token);
}
static void ask(uint32_t client, unsigned error, unsigned length, uint32_t value)
{
    uint32_t before = replies, prev = resumes;
    unsigned credit = client == Peer && (txn & 2);
    frame(client, 1, Port, msg, size, txn & 1, credit);
    pump();
    CHECK(replies == before + 1 && resumes == prev + credit && get(received + 28) == client);
    unsigned n = get(received + 20);
    CHECK(n == (length ? 17 + length : 14));
    uint8_t *p = received + 32;
    CHECK(p[0] == 2 && !memcmp(p+1, msg+1, 4) && p[5] == n-7 && !p[6]);
    CHECK(p[7] == 2 && p[8] == 4 && !p[9] && get(p + 10) == ((error << 16) | !!error));
    if (length) {
        CHECK(p[14] == 16 && p[15] == length && !p[16]);
        CHECK((length == 1 ? p[17] : get(p + 17)) == value && (length != 8 || !get(p + 21)));
    }
}
static void open_file(uint32_t client, const char *path, unsigned len, unsigned id)
{
    start(1); tlv(1, path, len);
    ask(client, 0, 4, id);
}
static void grant(uint32_t caller, unsigned n)
{
    start(4); number(2, n); number(1, caller);
    ask(Peer, 0, 8, token);
}
static void file_sequence(void)
{
    /* Shared ALLOC_BUFF works even with caller_id=0 before opening any file. */
    grant(0, Bytes);
    CHECK(fs.granted == Bytes);

    /* Open core files across multiple QRTR peer ports, including trailing NUL & optional TLV. */
    open_file(Peer, "/boot/modem_fs1", 15, 1);
    open_file(Peer, "/boot/modem_fs2", 16, 2); /* trailing NUL */
    start(1); tlv(1, "/boot/modem_fsc", 15); number(0x10, 42); ask(Peer2, 0, 4, 3);
    open_file(Peer2, "/boot/modem_fsg", 15, 4);
    open_file(Peer, "/oem/nvbk/static", 16, 5);
    open_file(Peer2, "/oem/nvbk/dynamic", 17, 6);

    for (unsigned i = 1; i <= 4; ++i) {
        io(i, 0, 0, 1, Bytes / Block); ask(i <= 2 ? Peer : Peer2, 0, 0, 0);
        CHECK(!memcmp(scratch+1, files[i-1]+1, Bytes));
        memset(scratch + 1, (int)(0xa0 + i), Bytes);
        io(i, 1, 0, 255, 1); ask(i <= 2 ? Peer : Peer2, 0, 0, 0);
        CHECK(!memcmp(scratch+1, files[i-1]+1, 255*Block));
        CHECK(files[i-1][255*Block+1] == 0x30 + i - 1);
        io(i, 1, 0, 1, Bytes / Block); ask(i <= 2 ? Peer : Peer2, 0, 0, 0);
        CHECK(!memcmp(scratch+1, files[i-1]+1, Bytes));
        memset(scratch + 1, 0, Bytes);
        io(i, 0, 0, 1, 1);
        put(msg + 22, Bytes / Block - 1); put(msg + 26, UINT32_MAX - 511);
        ask(Peer, 0, 0, 0);
        CHECK(scratch[Bytes] == 0xa0+i && !scratch[Bytes-Block]);
    }
    /* Relative offset (0) in RW_IOVEC and optional TLV 4 omitted. */
    memset(scratch + 1, 0x77, Block);
    io_addr(5, 1, 0, 0, 1, 1, 0); ask(Peer, 0, 0, 0);
    CHECK(files[4][1] == 0x77);
    memset(scratch + 1, 0, Block);
    io_addr(5, 0, 0, 0, 1, 1, 0); ask(Peer, 0, 0, 0);
    CHECK(scratch[1] == 0x77);
    /* is_force_sync=1 succeeds in RAM shadow (zero UFS writes). */
    io(5, 1, 1, 1, 1); ask(Peer, 0, 0, 0);
    CHECK(fs.sync_ok == 1);
    CHECK(fs.opened == 0x3f && fs.read_sectors == 4 * (Bytes / Block + 1) + 1);
    CHECK(fs.written_sectors == 4 * (Bytes / Block + 255) + 2);
}
static void invalid(void)
{
    start(1); tlv(1, "/boot/other", 11); ask(Peer, 1, 0, 0);
    CHECK(fs.last_refused != 0 && !strcmp(fs.refused_path, "/boot/other"));
    start(4); number(1, 1); number(2, 0); ask(Peer, 1, 0, 0);
    start(4); number(1, 1); number(2, Bytes+512); ask(Peer, 1, 0, 0);
    start(4); number(1, 1); number(2, 513); ask(Peer, 1, 0, 0);
    start(4); number(1, 1); number(2, Bytes); number(2, Bytes); ask(Peer, 2, 0, 0);
    start(6); number(1, 1); ask(Peer, 2, 0, 0);
    start(5); number(1, 0); ask(Peer, 1, 0, 0);
    start(5); number(1, UINT32_MAX); ask(Peer, 1, 0, 0);
    start(5); number(1, 1); ++msg[5]; ask(Peer, 2, 0, 0);
    start(5); number(1, 1); ++size; ask(Peer, 2, 0, 0);
    io(1, 2, 0, 1, 1); ask(Peer, 2, 0, 0);
    io(1, 0, 0, 0, 1); ask(Peer, 2, 0, 0);
    io(1, 0, 0, 1, 1); msg[21] = 255; ask(Peer, 2, 0, 0);
    io(1, 0, 0, 1, 1); msg[34] = 5; ask(Peer, 2, 0, 0);
    io(1, 0, 0, 1, 1); msg[34] = 1; ask(Peer, 2, 0, 0);
    io(1, 0, 0, 1, 1); msg[19] = 31; ask(Peer, 2, 0, 0);
    uint64_t old_read = fs.read_sectors, old_write = fs.written_sectors;
    memset(scratch+1, 0x55, 1024);
    for (unsigned write = 0; write < 2; ++write) {
        for (unsigned i = 0; i < 6; ++i) {
            io(1, write, 0, 2, 1);
            uint8_t *v = msg + 34;
            if (i == 0) put(v, UINT32_MAX);
            if (i == 1) put(v+4, token - Block);
            if (i == 2) put(v+4, token + 1);
            if (i == 3) put(v+8, UINT32_MAX);
            if (i == 4) put(v+8, 0);
            if (i == 5) put(v+8, Bytes / Block + 1);
            ask(Peer, 1, 0, 0);
            CHECK(files[0][1] == 0xa1 && scratch[1] == 0x55);
        }
    }
    CHECK(fs.read_sectors == old_read && fs.written_sectors == old_write);
    start(5); number(1, 1); ask(Peer, 0, 1, 1);
    io(1, 0, 0, 1, 1); ask(Peer, 0, 0, 0);
    start(5); number(1, 1); ask(Peer, 0, 1, 0);
}
static void burst(void)
{
    /* Ten confirmed requests arrive before the peer reads the first answer. */
    uint32_t old = replies, prev = resumes;
    start(5); number(1, 1);
    for (unsigned i = 0; i < AstonX70Intents; ++i) {
        msg[1] = (uint8_t)++txn;
        frame(Peer, 1, Port, msg, size, i & 1u, 1);
    }
    pump();
    CHECK(replies == old + AstonX70Intents && resumes == prev + AstonX70Intents);
    CHECK(!link.count && !link.refused && !fs.lost);
    /* With the reply queue artificially full, don't perform a RAM write. */
    uint64_t writes = fs.written_sectors;
    uint32_t prior = fs.received;
    io(1, 1, 0, 1, 1);
    frame(Peer, 1, Port, msg, size, 1, 1);
    link.count = AstonX70Queue - 1;
    CHECK(qcom_glink_poll(&apps) >= 0);
    CHECK(fs.written_sectors == writes && fs.received == prior && link.refused == 1);
    link.count = 0;
    pump();
}
static void teardown(void)
{
    start(2); number(1, 1); ask(Peer, 0, 0, 0);
    CHECK(!(fs.opened & 1) && (fs.opened & 2) && (fs.opened & 4));
    io(1, 0, 0, 1, 1); ask(Peer, 1, 0, 0);
    control(QCOM_QRTR_DEL_CLIENT, 0, Peer+99);
    CHECK(fs.opened == 0x3e && fs.granted == Bytes);
    /* DEL_CLIENT for Peer2 closes only Peer2's handles (slots 2,3,5 -> bits 4,8,32). */
    control(QCOM_QRTR_DEL_CLIENT, 0, Peer2);
    CHECK(fs.opened == 0x12 && fs.granted == Bytes);
    /* DEL_CLIENT for Peer closes remaining handles (slots 1,4 -> bits 2,16). */
    control(QCOM_QRTR_DEL_CLIENT, 0, Peer);
    CHECK(!fs.opened && !fs.client && !fs.granted);
    open_file(Peer, "/boot/modem_fs2", 15, 2); grant(2, Bytes);
    control(QCOM_QRTR_BYE, 0, 0);
    CHECK(!fs.opened && !fs.client && !fs.granted);
    control(QCOM_QRTR_HELLO, 0, 0);
    CHECK(announcements == 2);
    io(2, 0, 0, 1, 1); ask(Peer, 1, 0, 0);
    open_file(Peer, "/boot/modem_fs1", 15, 1);
    aston_x70_detach(&link);
    CHECK(!fs.router && !fs.opened && !fs.client && !link.rmtfs && !fs.lost);
    CHECK(scratch[0] == 0x61 && scratch[Bytes+1] == 0x61);
    for (unsigned i = 0; i < AstonX70RmtfsFiles; ++i) CHECK(files[i][0] == 0x75 && files[i][Bytes+1] == 0x75);
}
int main(void)
{
    setup(); file_sequence(); invalid(); burst(); teardown();
    printf("PASS X70 RMTFS in RAM: %u checks, %u responses, %u addressed credits, %llu read and %llu written sectors\n",
           checks, replies, resumes, (unsigned long long)fs.read_sectors, (unsigned long long)fs.written_sectors);
    return 0;
}
