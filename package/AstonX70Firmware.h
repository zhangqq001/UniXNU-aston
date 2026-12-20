/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef ASTON_X70_FIRMWARE_H
#define ASTON_X70_FIRMWARE_H
#include "QcomMdt.h"
#include "QcomSmem.h"
#ifdef __cplusplus
extern "C" {
#endif

enum {AstonX70Dtb, AstonX70Mpss, AstonX70Ipa, AstonX70ImageCount};
enum {
    AstonX70Peer = 1, AstonX70Inbound = 435, AstonX70Outbound = 428,
    AstonX70Desc = 478, AstonX70Tx = 479, AstonX70Rx = 480,
    AstonX70DsmBase = 0xd4d00000u, AstonX70DsmSize = 0x03300000,
    AstonX70IpccClient = 2, AstonX70GlinkSignal = 0, AstonX70Smp2pSignal = 2
};

typedef struct {
    const char *name;
    uint32_t base, size, pas, first_address;
    uint8_t relocatable;
} AstonX70Region;
extern const AstonX70Region aston_x70_regions[AstonX70ImageCount];

typedef struct {
    uint32_t span, loads, file_bytes, metadata;
} AstonX70Layout;

typedef struct {
    uint32_t items; /* bits 0..4: inbound, outbound, descriptor, TX FIFO, RX FIFO */
    uint32_t slave, ipa;
    uint8_t slave_present, ipa_present;
} AstonX70Survey;

/* Verify the layout of a joined read-only split image. Never place or authenticate
 * the firmware here. Keep scratch off the kernel stack. */
int aston_x70_layout(unsigned which, QcomMdtImage *scratch, uint64_t bytes, QcomMdtRead read, void *ctx,
                     AstonX70Layout *layout);
/* Stage an immutable source into two disjoint caller-owned RAM buffers.
 * Offsets are relative to the board region. Only the exact 4 KiB-aligned
 * image span and the original metadata bytes are used. No MMIO or PAS calls.
 * Supply private storage for the parser and result, separate from the buffers.
 * The result is valid only on success. A failed transfer clears both ranges. */
typedef struct {
    uint8_t *image, *metadata;
    size_t capacity, metadata_capacity;
} AstonX70Ram;
int aston_x70_prepare(unsigned which, QcomMdtImage *scratch, uint64_t bytes, QcomMdtRead read, void *ctx,
                      const AstonX70Ram *ram, AstonX70Layout *layout);
int aston_x70_survey(const QcomSmem *smem, AstonX70Survey *survey);

#ifdef __cplusplus
}
#endif
#endif
