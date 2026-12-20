/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* QMI service 14. Wire schema: linux-msm/rmtfs, qmi_rmtfs.qmi.
 * PJE110 gives the window size only. Never derive an address from its
 * zero DT reg value or from the layout of another phone. */
#include "AstonX70Rmtfs.h"
#include "AstonX70Control.h"

enum {Open = 1, Close, Transfer, Allocate, Status};
enum {Success = 0, Internal, Malformed};
enum {
    RefMalformed = 1, RefUnknownPath = 2, RefBadSlot = 3,
    RefBadAllocSize = 4, RefTransferBounds = 5, RefUnknownMsg = 6
};

static uint32_t word(const uint8_t *p)
{
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void put(uint8_t *p, uint32_t v)
{
    for (unsigned i = 0; i < 4; ++i) p[i] = (uint8_t)(v >> (8 * i));
}

typedef struct {const uint8_t *bytes; uint32_t length;} Field;

static void record_refusal(AstonX70Rmtfs *fs, uint32_t msg_id, uint32_t reason, uint32_t arg)
{
    if (!fs->last_refused)
        fs->last_refused = (msg_id & 0xffu) | ((reason & 0xffu) << 8) | ((arg & 0xffffu) << 16);
}

static void record_path(AstonX70Rmtfs *fs, const uint8_t *bytes, uint32_t length)
{
    if (fs->refused_path[0]) return;
    uint32_t n = length < sizeof fs->refused_path - 1 ? length : (uint32_t)(sizeof fs->refused_path - 1);
    for (uint32_t i = 0; i < n; ++i) {
        uint8_t ch = bytes[i];
        fs->refused_path[i] = (ch >= 32 && ch < 127) ? (char)ch : '?';
    }
    fs->refused_path[n] = 0;
}

/* Parse the whole vector before touching RAM. Validate every TLV header and
 * bounds, disallow duplicate mandatory TLVs, and ignore optional TLVs (>= 0x10)
 * per QMI wire conventions. TLV 4 (is_force_sync) on Transfer is optional. */
static int fields(const QcomQmiMessage *m, Field f[5])
{
    uint32_t seen = 0;
    unsigned last = m->message == Transfer ? 4 : m->message == Allocate ? 2 : 1;
    unsigned required = m->message == Transfer ? 7u : (1u << last) - 1u;
    for (uint32_t at = 0; at < m->length;) {
        if (m->length - at < 3) return Malformed;
        const uint8_t *t = m->tlvs + at;
        unsigned id = t[0];
        uint32_t n = t[1] | (uint32_t)t[2] << 8;
        if (!id || n > m->length - at - 3) return Malformed;
        if (id >= 0x10) {
            at += n + 3;
            continue;
        }
        if (id > last || !n || f[id].bytes) return Malformed;
        f[id] = (Field){t + 3, n};
        seen |= 1u << (id - 1);
        at += n + 3;
    }
    return (seen & required) == required ? Success : Malformed;
}

static int name_eq(const uint8_t *bytes, uint32_t len, const char *lit)
{
    uint32_t j = 0;
    while (j < len && lit[j] && bytes[j] == (uint8_t)lit[j]) ++j;
    return j == len && !lit[j];
}

static uint32_t file_id(const AstonX70Rmtfs *fs, Field path, uint32_t *clean_len)
{
    static const struct {uint32_t slot; const char *name;} table[] = {
        {0, "/boot/modem_fs1"},   {0, "modem_fs1"},   {0, "modemst1"},
        {1, "/boot/modem_fs2"},   {1, "modem_fs2"},   {1, "modemst2"},
        {2, "/boot/modem_fsc"},   {2, "modem_fsc"},   {2, "fsc"},
        {3, "/boot/modem_fsg"},   {3, "modem_fsg"},   {3, "fsg"},
        {4, "/oem/nvbk/static"},  {4, "/oppo/oem_partion"}, {4, "oem_stanvbk"},
        {5, "/oem/nvbk/dynamic"}, {5, "oem_dycnvbk"},
    };
    uint32_t len = path.length;
    if (len && path.bytes[len - 1] == 0) --len;
    if (clean_len) *clean_len = len;
    if (!len) return 0;
    for (unsigned i = 0; i < sizeof table / sizeof table[0]; ++i) {
        if (name_eq(path.bytes, len, table[i].name)) {
            uint32_t slot = table[i].slot;
            if (!fs->ram.files[slot].bytes || !fs->ram.files[slot].length) return 0;
            return slot + 1;
        }
    }
    return 0;
}

static int transfer(AstonX70Rmtfs *fs, unsigned slot, const Field f[5])
{
    if (f[2].length != 1 || f[2].bytes[0] > 1) {
        record_refusal(fs, Transfer, RefMalformed, 2);
        return Malformed;
    }
    uint8_t force_sync = 0;
    if (f[4].bytes) {
        if (f[4].length != 1 || f[4].bytes[0] > 1) {
            record_refusal(fs, Transfer, RefMalformed, 4);
            return Malformed;
        }
        force_sync = f[4].bytes[0];
    }
    const unsigned write = f[2].bytes[0], count = f[3].bytes[0];
    if (!count || f[3].length != 1 + 12 * count) {
        record_refusal(fs, Transfer, RefMalformed, count);
        return Malformed;
    }
    if (!fs->granted) {
        record_refusal(fs, Transfer, RefTransferBounds, 0);
        return Internal;
    }
    const AstonX70RmtfsSpan file = fs->ram.files[slot];
    const uint32_t base = fs->ram.bus_address, granted = fs->granted;
    /* All or nothing. The caller owns the immutable request bytes for both
     * passes. The three input words may be near UINT32_MAX. */
    for (unsigned i = 0; i < count; ++i) {
        const uint8_t *v = f[3].bytes + 1 + i * 12;
        uint32_t sector = word(v), address = word(v + 4), sectors = word(v + 8);
        uint64_t n = (uint64_t)sectors * AstonX70RmtfsSector;
        uint32_t off = 0;
        if (!sectors) {
            record_refusal(fs, Transfer, RefTransferBounds, 1);
            return Internal;
        }
        if (address >= base && address - base < granted) {
            off = address - base;
        } else if (address < granted) {
            off = address;
        } else {
            record_refusal(fs, Transfer, RefTransferBounds, (address >> 16) & 0xffffu);
            return Internal;
        }
        if (n > (uint64_t)(granted - off) ||
            (off % AstonX70RmtfsSector) ||
            n + (uint64_t)sector * AstonX70RmtfsSector > file.length) {
            record_refusal(fs, Transfer, RefTransferBounds, sectors & 0xffffu);
            return Internal;
        }
    }
    uint64_t total = 0;
    for (unsigned i = 0; i < count; ++i) {
        const uint8_t *v = f[3].bytes + 1 + i * 12;
        uint32_t sector = word(v), address = word(v + 4), sectors = word(v + 8);
        uint32_t off = (address >= base && address - base < granted) ? (address - base) : address;
        uint8_t *a = file.bytes + (uint64_t)sector * AstonX70RmtfsSector;
        uint8_t *b = fs->ram.window.bytes + off;
        uint32_t n = sectors * AstonX70RmtfsSector;
        if (write) __builtin_memcpy(a, b, n);
        else __builtin_memcpy(b, a, n);
        total += n;
    }
    if (!write) {
#if defined(__aarch64__)
        __asm__ volatile("dsb sy" ::: "memory");
#endif
    }
    if (force_sync) ++fs->sync_ok;
    if (write) fs->written_sectors += total / AstonX70RmtfsSector;
    else fs->read_sectors += total / AstonX70RmtfsSector;
    return Success;
}

void aston_x70_rmtfs_reset(AstonX70Rmtfs *fs, uint32_t client)
{
    if (!fs) return;
    if (!client) {
        fs->opened = fs->client = fs->errors = fs->granted = 0;
        for (unsigned i = 0; i < AstonX70RmtfsFiles; ++i) fs->owner[i] = 0;
        return;
    }
    for (unsigned i = 0; i < AstonX70RmtfsFiles; ++i) {
        if (fs->owner[i] == client) {
            uint32_t mask = 1u << i;
            fs->opened &= ~mask;
            fs->errors &= ~mask;
            fs->owner[i] = 0;
        }
    }
    if (!fs->opened) {
        fs->client = 0;
        fs->granted = 0;
    }
}

static int request(AstonX70Rmtfs *fs, const QcomQmiMessage *m, uint32_t peer, uint8_t *value, unsigned *length)
{
    Field f[5] = {0};
    if (m->message < Open || m->message > Status) {
        record_refusal(fs, m->message, RefUnknownMsg, m->length & 0xffffu);
        return Malformed;
    }
    if (fields(m, f)) {
        record_refusal(fs, m->message, RefMalformed, m->length & 0xffffu);
        return Malformed;
    }
    if (m->message == Open) {
        uint32_t clean_len = 0;
        uint32_t id = file_id(fs, f[1], &clean_len);
        if (!id) {
            record_refusal(fs, Open, RefUnknownPath, clean_len & 0xffffu);
            record_path(fs, f[1].bytes, clean_len);
            return Internal;
        }
        fs->client = peer;
        fs->owner[id - 1] = peer;
        fs->opened |= 1u << (id - 1);
        put(value, id);
        *length = 4;
        return Success;
    }
    if (f[1].length != 4) {
        record_refusal(fs, m->message, RefMalformed, f[1].length & 0xffffu);
        return Malformed;
    }
    if (m->message == Allocate) {
        if (f[2].length != 4) {
            record_refusal(fs, Allocate, RefMalformed, f[2].length & 0xffffu);
            return Malformed;
        }
        uint32_t n = word(f[2].bytes);
        if (!n || n > fs->ram.window.length || n % AstonX70RmtfsSector) {
            record_refusal(fs, Allocate, RefBadAllocSize, (n >> 12) & 0xffffu);
            return Internal;
        }
        if (n > fs->granted) fs->granted = n;
        put(value, fs->ram.bus_address);
        put(value + 4, 0);
        *length = 8;
        return Success;
    }
    uint32_t slot = word(f[1].bytes) - 1;
    if (slot >= AstonX70RmtfsFiles || !(fs->opened & (1u << slot))) {
        record_refusal(fs, m->message, RefBadSlot, word(f[1].bytes) & 0xffffu);
        return Internal;
    }
    uint32_t mask = 1u << slot;
    if (m->message == Close) {
        fs->opened &= ~mask;
        fs->errors &= ~mask;
        fs->owner[slot] = 0;
        if (!fs->opened) {
            fs->client = 0;
            fs->granted = 0;
        }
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
    for (unsigned i = 0; i < AstonX70RmtfsFiles; ++i)
        if (fs->ram.files[i].bytes && overlaps(fs->ram.files[i], rx)) return;
    ++fs->received;
    uint8_t reply[25] = {QCOM_QMI_RESPONSE, data[1], data[2], data[3], data[4], 7, 0, 2, 4, 0};
    QcomQmiMessage m;
    unsigned extra = 0;
    int result = Malformed;
    if (!qcom_qmi_parse(data, length, &m) && m.length == length - QCOM_QMI_HEADER)
        result = request(fs, &m, peer, reply + 17, &extra);
    else
        record_refusal(fs, (uint32_t)data[3] | ((uint32_t)data[4] << 8), RefMalformed, length & 0xffffu);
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
        if (i >= AstonX70RmtfsCoreFiles && i < AstonX70RmtfsFiles && !f.bytes && !f.length) continue;
        if (!f.bytes || !f.length || f.length % AstonX70RmtfsSector ||
            (uintptr_t)f.bytes > UINTPTR_MAX - f.length ||
            overlaps(f, (AstonX70RmtfsSpan){(uint8_t *)fs, sizeof *fs}) ||
            overlaps(f, owner)) return AstonX70Invalid;
        for (unsigned j = 0; j < i; ++j)
            if (ram->files[j].bytes && overlaps(f, ram->files[j])) return AstonX70Invalid;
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
