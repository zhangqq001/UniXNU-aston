/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef ASTON_X70_LINK_H
#define ASTON_X70_LINK_H
#include <stddef.h>
#include "AstonX70Control.h"
#include "AstonX70Rmtfs.h"
#include "QcomGlink.h"
#ifdef __cplusplus
extern "C" {
#endif
/* PJE110 IPCRTR offers 5x2048, 3x8192 and 2x17408 bytes. QcomGlink takes a
 * uniform size. Reserve the largest size for all ten intents outside the stack. */
/* One full round of confirmed requests needs one reply and one RESUME_TX
 * per intent. Keep four more slots for HELLO, announcements and a query. */
enum {AstonX70IntentBytes = 17408, AstonX70Intents = 10, AstonX70Queue = AstonX70Intents * 2 + 4};
enum {AstonX70ClientPort = 0x4000, AstonX70LocatorPort = 0x4001};
/* One explicitly requested, serialized sample. No periodic radio traffic. */
typedef struct {
    uint64_t started_ms, last_ms;
    uint16_t transaction;
    uint8_t active, next;
    int result;
} AstonX70Scan;
typedef struct {
    QcomGlink *glink;
    QcomGlinkChannel *channel;
    AstonX70Control control;
    AstonX70Rmtfs *rmtfs;
    AstonX70RmtfsRam ram;
    AstonX70Scan scan;
    struct {uint16_t length, query_txn; uint8_t bytes[512];} tx[AstonX70Queue];
    uint32_t head, count, up, resets, bad, refused, sent, locator_received, locator_answered;
} AstonX70Link;
/* Bind once to an initialized, dedicated MPSS GLINK, never to the ADSP link.
 * The owner provides stable storage for the link, channel and RX buffers. */
int aston_x70_attach(AstonX70Link *link, QcomGlink *glink, uint8_t *storage, size_t capacity);
/* Opt in after attach and before the first poll. The passive survey has no
 * RAM backend and never calls this. Keep the disposable copies until detach. */
int aston_x70_serve_ram(AstonX70Link *link, AstonX70Rmtfs *fs, const AstonX70RmtfsRam *ram);
int aston_x70_pump(AstonX70Link *link, uint64_t now_ms);
/* Call after HELLO. Continue calling pump until scan.active clears. The
 * control.status valid bits describe the available fields. With no usable
 * card, only the card sample is returned. No manual queries during a scan. */
int aston_x70_sample(AstonX70Link *link, uint64_t now_ms);
void aston_x70_detach(AstonX70Link *link);
#ifdef __cplusplus
}
#endif
#endif
