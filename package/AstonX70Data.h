/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef ASTON_X70_DATA_H
#define ASTON_X70_DATA_H
#include "AstonX70Control.h"
#ifdef __cplusplus
extern "C" {
#endif

enum {
    AstonX70PdpCount = 4, AstonX70MaxIp = 9216, AstonX70MaxBatch = 64,
    AstonX70Unsupported = -8, AstonX70Full = -9
};

/* One link owner binds each mux only after verifying the interface and bearer
 * with WDS. A mux ID is independent of the SIM slot and PDP index. */
typedef struct {uint16_t mtu; uint8_t mux, active;} AstonX70Route;
typedef struct {
    const uint8_t *ip;
    uint16_t length;
    uint8_t pdp, version;
} AstonX70Packet;
typedef struct {
    AstonX70Packet packets[AstonX70MaxBatch];
    unsigned count, unknown, commands;
} AstonX70Batch;

/* Pure packet operations. The owner holds the current WDA result and the
 * immutable input until it consumes the batch. Provide disjoint output space.
 * Only uncoalesced QMAPv5 with complete IP packets is supported. Ingress
 * checksum hints are never promoted to verified checksums by this layer. */
int aston_x70_split(const AstonX70Control *control, const AstonX70Route routes[AstonX70PdpCount],
                     const uint8_t *data, uint32_t length, AstonX70Batch *out);
int aston_x70_encode(const AstonX70Control *control, const AstonX70Route routes[AstonX70PdpCount],
                      unsigned pdp, const uint8_t *ip, uint32_t length, uint8_t *frame, uint32_t capacity);
#ifdef __cplusplus
}
#endif
#endif
