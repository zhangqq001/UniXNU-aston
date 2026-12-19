/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef ASTON_X70_LINK_H
#define ASTON_X70_LINK_H
#include <stddef.h>
#include "AstonX70Control.h"
#include "QcomGlink.h"
#ifdef __cplusplus
extern "C" {
#endif
/* PJE110 IPCRTR offers 5x2048, 3x8192 and 2x17408 bytes. QcomGlink takes a
 * uniform size. Reserve the largest size for all ten intents outside the stack. */
enum {AstonX70IntentBytes = 17408, AstonX70Intents = 10, AstonX70Queue = 16};
typedef struct {
    QcomGlink *glink;
    QcomGlinkChannel *channel;
    AstonX70Control control;
    struct {uint16_t length, query_txn; uint8_t bytes[512];} tx[AstonX70Queue];
    uint32_t head, count, up, resets, bad, refused, sent;
} AstonX70Link;
/* Bind once to an initialized, dedicated MPSS GLINK, never to the ADSP link.
 * The owner provides stable storage for the link, channel and RX buffers. */
int aston_x70_attach(AstonX70Link *link, QcomGlink *glink, uint8_t *storage, size_t capacity);
int aston_x70_pump(AstonX70Link *link, uint64_t now_ms);
void aston_x70_detach(AstonX70Link *link);
#ifdef __cplusplus
}
#endif
#endif
