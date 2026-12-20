/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* QMI service 14. Wire schema: linux-msm/rmtfs, qmi_rmtfs.qmi.
 * PJE110 gives the window size only. Never derive an address from its
 * zero DT reg value or from the layout of another phone. */
#include "AstonX70Rmtfs.h"
#include "AstonX70Control.h"

enum {Open = 1, Close, Transfer, Allocate, Status};
enum {Success = 0, Internal, Malformed};

static uint32_t word(const uint8_t *p)
{
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void put(uint8_t *p, uint32_t v)
{
    for (unsigned i = 0; i < 4; ++i) p[i] = (uint8_t)(v >> (8 * i));
}

typedef struct {const uint8_t *bytes; uint32_t length;} Field;

/* Parse the whole vector before touching RAM. Accept any order, exactly
 * one of each required field, and no truncated or unrecognized values. */
static int fields(const QcomQmiMessage *m, Field f[5])
{
    uint32_t seen = 0;
    unsigned last = m->message == Transfer ? 4 : m->message == Allocate ? 2 : 1;
    for (uint32_t at = 0; at < m->length;) {
        if (m->length - at < 3) return Malformed;
        const uint8_t *t = m->tlvs + at;
        unsigned id = t[0];
        uint32_t n = t[1] | (uint32_t)t[2] << 8;
        if (!id || id > last || !n || n > m->length - at - 3 || f[id].bytes) return Malformed;
        f[id] = (Field){t + 3, n};
        seen |= 1u << (id - 1);
        at += n + 3;
    }
    return seen == (1u << last) - 1u ? Success : Malformed;
}

static uint32_t file_id(Field path)
{
    static const char *const names[] = {"/boot/modem_fs1", "/boot/modem_fs2", "/boot/modem_fsc", "/boot/modem_fsg"};
    for (unsigned i = 0; i < AstonX70RmtfsFiles; ++i) {
        uint32_t j = 0;
        while (j < path.length && names[i][j] && path.bytes[j] == (uint8_t)names[i][j]) ++j;
        if (j == path.length && !names[i][j]) return i + 1;
    }
    return 0;
}

static int transfer(AstonX70Rmtfs *fs, unsigned slot, const Field f[5])
{
    if (f[2].length != 1 || f[4].length != 1 || f[2].bytes[0] > 1 || f[4].bytes[0] > 1)
        return Malformed;
    const unsigned write = f[2].bytes[0], count = f[3].bytes[0];
    if (!count || f[3].length != 1 + 12 * count) return Malformed;
    if (f[4].bytes[0]) {++fs->flush_refused; return Internal;}
    const AstonX70RmtfsSpan file = fs->ram.files[slot];
    const uint32_t base = fs->ram.bus_address, granted = fs->granted[slot];
    uint32_t total = 0;
    /* All or nothing. The caller owns the immutable request bytes for both
     * passes. The three input words may be near UINT32_MAX. */
    for (unsigned i = 0; i < count; ++i) {
        const uint8_t *v = f[3].bytes + 1 + i * 12;
        uint32_t sector = word(v), address = word(v + 4), sectors = word(v + 8);
        uint64_t n = (uint64_t)sectors * AstonX70RmtfsSector;
        if (!sectors || address < base || address % AstonX70RmtfsSector ||
            n + (address - base) > granted || n + total > granted ||
            n + (uint64_t)sector * AstonX70RmtfsSector > file.length) return Internal;
        total += (uint32_t)n;
    }
    for (unsigned i = 0; i < count; ++i) {
        const uint8_t *v = f[3].bytes + 1 + i * 12;
        uint8_t *a = file.bytes + word(v) * AstonX70RmtfsSector;
        uint8_t *b = fs->ram.window.bytes + (word(v + 4) - base);
        uint32_t n = word(v + 8) * AstonX70RmtfsSector;
        if (write) __builtin_memcpy(a, b, n);
        else __builtin_memcpy(b, a, n);
    }
    if (write) fs->written_sectors += total / AstonX70RmtfsSector;
    else fs->read_sectors += total / AstonX70RmtfsSector;
    return Success;
}

void aston_x70_rmtfs_reset(AstonX70Rmtfs *fs, uint32_t client)
{
    if (!fs || (client && fs->client != client)) return;
    fs->opened = fs->client = fs->errors = 0;
    for (unsigned i = 0; i < AstonX70RmtfsFiles; ++i) fs->granted[i] = 0;
}

static int request(AstonX70Rmtfs *fs, const QcomQmiMessage *m, uint32_t peer, uint8_t *value, unsigned *length)
{
    Field f[5] = {0};
    if (m->message < Open || m->message > Status || fields(m, f)) return Malformed;
    if (fs->client && fs->client != peer) return Internal;
    if (m->message == Open) {
        uint32_t id = file_id(f[1]);
        if (!id) return Internal;
        fs->client = peer;
        fs->opened |= 1u << (id - 1);
        put(value, id);
        *length = 4;
        return Success;
    }
    if (f[1].length != 4) return Malformed;
    uint32_t slot = word(f[1].bytes) - 1;
    if (slot >= AstonX70RmtfsFiles || !(fs->opened & (1u << slot))) return Internal;
    uint32_t mask = 1u << slot;
    if (m->message == Close) {
        fs->opened &= ~mask;
        fs->errors &= ~mask;
        fs->granted[slot] = 0;
        if (!fs->opened) fs->client = 0;
    } else if (m->message == Allocate) {
        if (f[2].length != 4) return Malformed;
        uint32_t n = word(f[2].bytes);
        if (!n || n > fs->ram.window.length || n % AstonX70RmtfsSector) return Internal;
        fs->granted[slot] = n;
        put(value, fs->ram.bus_address);
        put(value + 4, 0);
        *length = 8;
    } else if (m->message == Status) {
        value[0] = !!(fs->errors & mask);
        *length = 1;
    } else {
        int result = transfer(fs, slot, f);
        if (result == Internal) fs->errors |= mask;
        if (result == Success) fs->errors &= ~mask;
        return result;
    }
    return Success;
}

static int overlaps(AstonX70RmtfsSpan a, AstonX70RmtfsSpan b)
{
    uintptr_t x = (uintptr_t)a.bytes, y = (uintptr_t)b.bytes;
    return x <= y ? y - x < a.length : x - y < b.length;
}

static void receive(void *ctx, QcomQrtr *q, uint32_t port, uint32_t node, uint32_t peer,
                    const uint8_t *data, uint32_t length)
{
    AstonX70Rmtfs *fs = ctx;
    if (!fs || !q || q != fs->router || !q->hello_received || q->remote_node != AstonX70ModemNode ||
        port != AstonX70RmtfsPort || node != AstonX70ModemNode || !peer || peer >= QCOM_QRTR_PORT_CTRL ||
        !data || length < QCOM_QMI_HEADER || data[0] != QCOM_QMI_REQUEST) return;
    /* The second pass must read the same request as the first, even if the
     * host adapter accidentally puts its receive buffer in the RAM backend. */
    AstonX70RmtfsSpan rx = {(uint8_t *)(uintptr_t)data, length};
    if (overlaps(fs->ram.window, rx)) return;
    for (unsigned i = 0; i < AstonX70RmtfsFiles; ++i) if (overlaps(fs->ram.files[i], rx)) return;
    ++fs->received;
    uint8_t reply[25] = {QCOM_QMI_RESPONSE, data[1], data[2], data[3], data[4], 7, 0, 2, 4, 0};
    QcomQmiMessage m;
    unsigned extra = 0;
    int result = Malformed;
    if (!qcom_qmi_parse(data, length, &m) && m.length == length - QCOM_QMI_HEADER)
        result = request(fs, &m, peer, reply + 17, &extra);
    if (result) {
        ++fs->refused;
        reply[10] = 1;
        reply[12] = (uint8_t)result;
    } else if (extra) {
        reply[5] += (uint8_t)(3 + extra);
        reply[14] = 0x10;
        reply[15] = (uint8_t)extra;
    }
    if (qcom_qrtr_send_data(q, port, node, peer, reply, QCOM_QMI_HEADER + reply[5])) ++fs->lost;
}

int aston_x70_rmtfs_check(AstonX70Rmtfs *fs, const AstonX70RmtfsRam *ram, AstonX70RmtfsSpan owner)
{
    if (!fs || !ram || !owner.bytes || !owner.length ||
        overlaps(owner, (AstonX70RmtfsSpan){(uint8_t *)fs, sizeof *fs}) ||
        !ram->bus_address || ram->bus_address % 4096 || ram->window.length != AstonX70RmtfsWindow ||
        (uint64_t)ram->bus_address + ram->window.length > (1ull << 32)) return AstonX70Invalid;
    for (unsigned i = 0; i <= AstonX70RmtfsFiles; ++i) {
        AstonX70RmtfsSpan f = i == AstonX70RmtfsFiles ? ram->window : ram->files[i];
        if (!f.bytes || !f.length || f.length % AstonX70RmtfsSector ||
            (uintptr_t)f.bytes > UINTPTR_MAX - f.length ||
            overlaps(f, (AstonX70RmtfsSpan){(uint8_t *)fs, sizeof *fs}) ||
            overlaps(f, owner)) return AstonX70Invalid;
        for (unsigned j = 0; j < i; ++j)
            if (overlaps(f, ram->files[j])) return AstonX70Invalid;
    }
    return AstonX70Ok;
}

int aston_x70_rmtfs_bind(AstonX70Rmtfs *fs, QcomQrtr *q, const AstonX70RmtfsRam *ram)
{
    if (!q || q->local_node != AstonX70AppsNode || !q->send || q->hello_received ||
        aston_x70_rmtfs_check(fs, ram, (AstonX70RmtfsSpan){(uint8_t *)q, sizeof *q})) return AstonX70Invalid;
    for (unsigned i = 0; i < q->local_count; ++i)
        if (q->local[i].port == AstonX70RmtfsPort || q->local[i].service == AstonX70RmtfsService)
            return AstonX70Busy;
    if (qcom_qrtr_add_service(q, AstonX70RmtfsService, AstonX70RmtfsInstance, AstonX70RmtfsPort, receive, fs))
        return AstonX70Busy;
    *fs = (AstonX70Rmtfs){.ram = *ram, .router = q};
    return AstonX70Ok;
}
