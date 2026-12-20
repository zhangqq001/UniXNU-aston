// SPDX-License-Identifier: BSD-2-Clause-Patent
/* Synthetic WDA replies and generated IP datagrams. No sockets or packet capture. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../AstonX70Data.h"
#include "../AstonX70Link.h"

static unsigned checks;
#define CHECK(x) do { if (!(x)) {fprintf(stderr, "line %d: %s\n", __LINE__, #x); exit(1);} ++checks; } while (0)
static AstonX70Control owner;
static AstonX70Batch batch;
static AstonX70Route routes[] = {{1500, 41, 1}, {9216, 5, 1}, {1500, 8, 0}, {1500, 14, 1}};
static uint8_t receive[65536 + 1], ip[9216], tx[9224+2], last[64];
static void le(uint8_t *p, uint32_t v) {for (unsigned i = 0; i < 4; ++i) p[i] = (uint8_t)(v >> (8*i));}
static void be(uint8_t *p, uint32_t v) {p[0] = v >> 8; p[1] = v;}
static int send(void *ctx, const uint8_t *data, uint32_t n)
{
    (void)ctx;
    CHECK(n <= sizeof last);
    memcpy(last, data, n);
    return 0;
}
static void deliver(unsigned type, const uint8_t *d, unsigned n)
{
    uint8_t b[256] = {1};
    CHECK(n < 220);
    le(b+4, type);
    le(b+12, type == 1 ? 101 : QCOM_QRTR_PORT_CTRL);
    le(b+20, n); le(b+24, 1); le(b+28, type == 1 ? AstonX70ClientPort : QCOM_QRTR_PORT_CTRL);
    memcpy(b + 32, d, n);
    CHECK(!aston_x70_feed(&owner, b, 32 + ((n+3)&~3u)));
}
static void control(unsigned type)
{
    uint8_t d[20] = {0};
    le(d,type);
    if (type != 2) {le(d+4,26); le(d+8,1); le(d+16,101);}
    deliver(type,d,sizeof d);
}
static unsigned attr(uint8_t *p, unsigned tag, uint32_t value)
{
    p[0] = tag; p[1] = 4; p[2] = 0; le(p+3,value);
    return 7;
}
static void format(void)
{
    CHECK(aston_x70_service(AstonX70DataFormat) == 26 && AstonX70BasicCount == 3);
    CHECK(!aston_x70_open(&owner, send, 0, AstonX70ClientPort));
    control(2); control(4);
    CHECK(aston_x70_query(&owner, AstonX70DataFormat, 10) == AstonX70Waiting);
    const uint8_t get[] = {0,1,0,0x21,0,0,0};
    CHECK(!memcmp(last+32,get,7));
    CHECK(aston_x70_split(&owner,routes,ip,20,&batch) == AstonX70NoEndpoint);
    uint8_t m[128] = {2,1,0,0x21,0,0,0, 2,4,0,0,0,0,0, 0x10,1,0,0};
    unsigned at = 18;
    at += attr(m+at,0x11,2);
    at += attr(m+at,0x13,9);
    at += attr(m+at,0x12,9);
    at += attr(m+at,0x15,63);
    at += attr(m+at,0x16,64844);
    at += attr(m+at,0x17,32);
    at += attr(m+at,0x18,16384);
    at += attr(m+at,0x1a,0);
    m[5] = at - 7;
    AstonX70Status value = {0};
    for (unsigned i = 0; i < at; ++i) CHECK(aston_x70_reply(AstonX70DataFormat,1,m,i,&value) == AstonX70Invalid);
    for (unsigned i = 0; i < 8; ++i) {
        memcpy(m+at,m+18+i*7,7);
        m[5] = at;
        CHECK(aston_x70_reply(AstonX70DataFormat,1,m,at+7,&value) == AstonX70Invalid && !value.valid);
    }
    m[5] = at - 7;
    for (unsigned i = 0; i < 4; ++i) {
        unsigned offset = i ? 18+(i-1)*7 : 14;
        uint8_t save = m[offset];
        m[offset] = 0x55;
        CHECK(aston_x70_reply(AstonX70DataFormat,1,m,at,&value) == AstonX70Invalid && !value.valid);
        m[offset] = save;
    }
    deliver(1,m,at);
    const AstonX70Format *f = &owner.status.format;
    CHECK(!owner.result && owner.status.valid == (1u << AstonX70DataFormat));
    CHECK(f->link == 2 && f->ul_protocol == 9 && f->dl_protocol == 9 && !f->qos);
    CHECK(f->ul_packets == 32 && f->dl_packets == 63 && f->dl_bytes == 64844 && f->ul_bytes == 16384);
}
static void make(unsigned v, unsigned n)
{
    for (unsigned i=0;i<n;++i) ip[i] = (uint8_t)(n + 17*i);
    if (v == 4) {
        ip[0] = 0x45;
        be(ip+2,n);
    } else {
        ip[0] = 0x60;
        be(ip+4,n-40);
    }
}
static unsigned append(uint8_t *out, unsigned pdp, unsigned v, unsigned n, unsigned pad)
{
    make(v,n);
    CHECK(aston_x70_encode(&owner,routes,pdp,ip,n,out,n+8) == (int)n+8);
    CHECK(out[0] == 0x40 && out[1] == routes[pdp].mux && out[2] == n/256 && out[3] == n%256);
    CHECK(out[4] == 4 && !(out[5]|out[6]|out[7]));
    out[0] |= pad;
    be(out+2,n+pad);
    memset(out+8+n,0,pad);
    return n+8+pad;
}
static void roundtrip(void)
{
    uint8_t *out = tx+1;
    tx[0] = 0xcd; tx[sizeof tx-1] = 0xee;
    for (unsigned v = 4; v <= 6; v += 2) {
        for (unsigned n = v == 4 ? 20 : 40; n <= 9216; n += 13) {
            make(v,n);
            CHECK(aston_x70_encode(&owner,routes,1,ip,n,out,n+7) == AstonX70Full);
            memcpy(out,ip,n);
            CHECK(aston_x70_encode(&owner,routes,1,out,n,out,n+8) == (int)n+8);
            CHECK(!aston_x70_split(&owner,routes,out,n+8,&batch) && batch.count == 1);
            CHECK(batch.packets[0].pdp == 1 && batch.packets[0].version == v &&
                  batch.packets[0].length == n && !memcmp(batch.packets[0].ip,ip,n));
        }
    }
    unsigned n = append(out,1,6,9216,0);
    CHECK(!aston_x70_split(&owner,routes,out,n,&batch) && batch.count == 1);
    CHECK(tx[0] == 0xcd && tx[sizeof tx-1] == 0xee);
    for (unsigned i = 0; i < 64; ++i) {
        n = append(out,0,4,1457,i);
        out[5] = 0x80;
        CHECK(!aston_x70_split(&owner,routes,out,n,&batch) && batch.count == 1 &&
              batch.packets[0].length == 1457 && !memcmp(batch.packets[0].ip, ip, 1457));
    }
}
static void aggregate(void)
{
    uint8_t *p = receive + 1;
    unsigned at = append(p,0,4,27,1);
    uint8_t cmd[8] = {0x80,41,0,4,1,0,0,0};
    memcpy(p+at,cmd,sizeof cmd); at += sizeof cmd;
    unsigned skip = append(p+at,3,6,80,2);
    p[at+1] = 8; at += skip;
    unsigned second = at;
    at += append(p+at,1,6,1531,0);
    CHECK(!aston_x70_split(&owner,routes,p,at,&batch));
    CHECK(batch.count == 2 && batch.unknown == 1 && batch.commands == 1);
    CHECK(batch.packets[0].pdp == 0 && batch.packets[0].ip == p + 8 && batch.packets[0].length == 27);
    CHECK(batch.packets[1].pdp == 1 && batch.packets[1].ip == p + second + 8);
    for (unsigned i=second+1; i<at; ++i)
        CHECK(aston_x70_split(&owner,routes,p,i,&batch) < 0 && !batch.count && !batch.commands && !batch.unknown);
    /* A malformed final packet cannot publish earlier frames. */
    static const uint8_t bad[][2] = {{0,0},{0,0xc0},{1,255},{2,0xfe},{3,0},{4,2},{4,5},{5,8},{6,7},{7,1},
                                     {8,0x71},{12,0},{13,0x52}};
    for (unsigned i=0; i<sizeof bad/sizeof bad[0]; ++i) {
        uint8_t *field = p+second+bad[i][0], save = *field;
        *field = bad[i][1];
        CHECK(aston_x70_split(&owner,routes,p,at,&batch) < 0 && !batch.count);
        *field = save;
    }
    at = 0;
    for (unsigned i=0; i<63; ++i) at += append(p+at,3,4,512,0);
    CHECK(!aston_x70_split(&owner,routes,p,at,&batch) && batch.count == 63);
    at += append(p+at,0,4,100,0);
    CHECK(aston_x70_split(&owner,routes,p,at,&batch) == AstonX70Full && !batch.count);
    CHECK(aston_x70_split(&owner,routes,p,64845,&batch) == AstonX70Full);
}
static void limits(void)
{
    unsigned n = append(tx,0,4,1500,0);
    AstonX70Format good = owner.status.format;
    for (unsigned i = 0; i < 9; ++i) {
        AstonX70Format *f = &owner.status.format;
        if (i == 0) f->qos = 1;
        if (i == 1) f->link = 1;
        if (i == 2) f->dl_protocol = 8;
        if (i == 3) f->ul_protocol = 5;
        if (i == 4) f->ul_bytes = 0;
        if (i == 5) f->dl_packets = 0;
        if (i == 6) f->ul_packets = 0;
        if (i == 7) f->dl_min_pad = 64;
        if (i == 8) f->dl_bytes = 0;
        CHECK(aston_x70_split(&owner,routes,tx,n,&batch) == AstonX70Unsupported);
        CHECK(aston_x70_encode(&owner,routes,0,ip,1500,tx,n) == AstonX70Unsupported);
        *f = good;
    }
    CHECK(aston_x70_encode(&owner,routes,2,ip,1500,tx,n) == AstonX70Invalid);
    routes[1].mux = 41;
    CHECK(aston_x70_split(&owner,routes,tx,n,&batch) == AstonX70Invalid);
    routes[1].mux = 5; routes[0].mtu = 1499;
    CHECK(aston_x70_split(&owner,routes,tx,n,&batch) == AstonX70Invalid);
    routes[0].mtu = 1500;
    ip[0] = 0x44;
    CHECK(aston_x70_encode(&owner,routes,0,ip,1500,tx,n) == AstonX70Invalid);
    control(5);
    CHECK(!owner.status.valid && !owner.status.format.ul_protocol);
    CHECK(aston_x70_split(&owner,routes,tx,n,&batch) == AstonX70NoEndpoint);
    control(4);
    CHECK(aston_x70_split(&owner,routes,tx,n,&batch) == AstonX70NoEndpoint);
}
int main(void)
{
    format(); roundtrip(); aggregate(); limits();
    printf("PASS X70 WDA and uncoalesced QMAPv5 packets: %u checks\n", checks);
    return 0;
}
