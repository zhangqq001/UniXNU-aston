/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef ASTON_X70_EDGE_H
#define ASTON_X70_EDGE_H
#include "AstonX70Firmware.h"
#include "AstonX70Link.h"
#include "QcomSmp2p.h"

#ifdef __cplusplus
extern "C" {
#endif

enum {
    AstonX70FifoBytes = 16384, AstonX70DescriptorBytes = 32,
    AstonX70EdgeNew = 0, AstonX70EdgePrepared, AstonX70EdgeStarted,
    AstonX70EdgeLive, AstonX70EdgeStopped
};
enum {AstonX70Fatal = 1, AstonX70Ready = 2, AstonX70Handover = 4};
typedef void (*AstonX70Ring)(void *context, uint32_t client, uint32_t signal);
typedef struct {
    QcomSmem smem;
    QcomSmemPartition part;
    QcomSmp2p smp;
    QcomGlink glink;
    AstonX70Link link;
    AstonX70Ring ring;
    void *context;
    uint64_t start_ms, last_ms;
    uint32_t phase, slave, ready_seen, handover_seen, incoming_flags;
    uint32_t tx_offset, tx_bytes, desc_offset, out_offset, rx_offset, in_offset, rx_bytes;
    int error;
} AstonX70Edge;

/* Single owner. Pass zeroed, long-lived private storage off the kernel stack.
 * Before a cold MPSS boot the caller must hold the SMEM hardware mutex and
 * have exclusive ownership of a fresh edge. Never bind a running peer here.
 * No PAS, power, device mapping, interrupt registration or filesystem calls.
 * The caller provides the doorbell and keeps polling on its own workloop. */
int aston_x70_edge_prepare(AstonX70Edge *edge, const QcomSmem *smem, uint8_t *storage, size_t capacity,
                           AstonX70Ring ring, void *context);
/* Mark the first accepted boot once the peer has been released, after unlocking. */
int aston_x70_edge_start(AstonX70Edge *edge, uint64_t now_ms);
int aston_x70_edge_pump(AstonX70Edge *edge, uint64_t now_ms);
void aston_x70_edge_stop(AstonX70Edge *edge);

#ifdef __cplusplus
}
#endif
#endif
