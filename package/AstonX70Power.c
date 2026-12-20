/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "AstonX70Power.h"
#include "AstonX70Edge.h"
#include "QcomQmp.h"

static int arc(uint32_t address)
{
    return ((address >> 16) & 15) == 3 && !(address & 3);
}

int aston_x70_power_lookup(const uint8_t *db, size_t bytes, AstonX70Power *out)
{
    if (!out) return AstonX70PowerDb;
    *out = (AstonX70Power){0};
    AstonX70Power p = {0};
    static const char *const names[] = {"cx.lvl", "mss.lvl", "lcx.lvl", "lmx.lvl"};
    const unsigned want[] = {AstonX70CxLevel, AstonX70MssLevel};
    uint32_t addresses[4];
    int rc = 0;
    for (unsigned i = 0; i < 4; ++i) {
        QcomRpmhResource rail;
        if (qcom_cmd_db_find(db, bytes, names[i], &rail)) return AstonX70PowerDb;
        if (!arc(rail.address)) return AstonX70PowerAddress;
        for (unsigned j = 0; j < i; ++j)
            if (addresses[j] == rail.address) return AstonX70PowerAddress;
        addresses[i] = rail.address;
        if (i >= 2) continue;
        if (rail.level_count < 2 || rail.levels[0]) return AstonX70PowerLevel;
        for (unsigned j = 1; j < rail.level_count; ++j)
            if (rail.levels[j] < rail.levels[j - 1]) return AstonX70PowerLevel;
        /* The generic helper clamps to the last entry on an undersized
         * table. Never treat a clamped value as a successful request. */
        uint32_t index;
        if (qcom_rpmh_level_index(&rail, want[i], &index) || !index || index >= rail.level_count ||
            rail.levels[index] < want[i]) return AstonX70PowerLevel;
        p.addresses[i] = rail.address;
        p.indices[i] = index;
        p.levels[i] = rail.levels[index];
        if (p.levels[i] != want[i]) rc = AstonX70PowerNotExact;
    }
    *out = p;
    return rc;
}

unsigned aston_x70_owner_flags(uint32_t slave, int handover, int mailbox, int released)
{
    unsigned f = 0;
    if (slave != UINT32_MAX && !(slave & AstonX70Fatal)) {
        f |= AstonX70DspHealthy;
        if (slave & AstonX70Ready) f |= AstonX70DspReady;
        if (handover && (slave & AstonX70Handover)) f |= AstonX70DspReleased;
    }
    if (mailbox == QcomQmpOpen) f |= AstonX70MailboxIdle;
    if (released == 1) f |= AstonX70ReleaseAck;
    return f;
}

int aston_x70_power_request(const AstonX70Power *p, unsigned flags, uint32_t drv_id,
                            QcomRpmhWrite *writes, unsigned capacity)
{
    if (!p || flags != AstonX70OwnerMask || !drv_id || drv_id == UINT32_MAX) return AstonX70PowerOwner;
    if (!arc(p->addresses[0]) || !arc(p->addresses[1]) || p->addresses[0] == p->addresses[1])
        return AstonX70PowerAddress;
    if (!p->indices[0] || !p->indices[1] || p->indices[0] >= QCOM_RPMH_MAX_LEVELS ||
        p->indices[1] >= QCOM_RPMH_MAX_LEVELS || p->levels[0] != AstonX70CxLevel ||
        p->levels[1] != AstonX70MssLevel) return AstonX70PowerLevel;
    if (!writes || capacity < 12) return AstonX70PowerCapacity;
    const QcomRscLayout layout = qcom_rsc_layout(drv_id);
    const unsigned n = qcom_rpmh_active_request(&layout, AstonX70Tcs, p->addresses, p->indices, 2, writes, capacity);
    return n == 12 ? 12 : AstonX70PowerCapacity;
}
