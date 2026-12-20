/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef ASTON_X70_POWER_H
#define ASTON_X70_POWER_H
#include "QcomRpmh.h"
#ifdef __cplusplus
extern "C" {
#endif

/* PJE110 kalama-modem-pas. These are virtual ARC levels, not voltages
 * or hardware indices. The mx supply resolves to mss.lvl on this board. */
enum {
    AstonX70CxLevel = 384, AstonX70MssLevel = 320, AstonX70Tcs = 1,
    AstonX70PowerDb = -1, AstonX70PowerAddress = -2, AstonX70PowerLevel = -3,
    AstonX70PowerNotExact = -4, AstonX70PowerOwner = -5,
    AstonX70PowerCapacity = -6
};

typedef struct {
    uint32_t addresses[2], indices[2], levels[2];
} AstonX70Power;

/* The ADSP thread owns QMP and TCS 1. Check both its handover and the
 * release completion. TCS 0 and 2 stay with the existing devices. */
enum {
    AstonX70DspReady = 1, AstonX70DspReleased = 2, AstonX70MailboxIdle = 4,
    AstonX70ReleaseAck = 8, AstonX70DspHealthy = 16, AstonX70OwnerMask = 31
};

int aston_x70_power_lookup(const uint8_t *db, size_t bytes, AstonX70Power *out);
unsigned aston_x70_owner_flags(uint32_t slave, int handover, int mailbox, int released);
/* Build only a request in private RAM. A thread must also own the hardware and
 * aggregate the existing requests before issuing anything. This code does
 * not send, clear, or change an existing vote. */
int aston_x70_power_request(const AstonX70Power *power, unsigned flags, uint32_t drv_id,
                            QcomRpmhWrite *writes, unsigned capacity);

#ifdef __cplusplus
}
#endif
#endif
