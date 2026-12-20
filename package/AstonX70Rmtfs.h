/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef ASTON_X70_RMTFS_H
#define ASTON_X70_RMTFS_H
#include "QcomQrtr.h"
#ifdef __cplusplus
extern "C" {
#endif

enum {
    AstonX70RmtfsService = 14, AstonX70RmtfsInstance = 1, AstonX70RmtfsPort = 0x4002,
    AstonX70RmtfsSector = 512, AstonX70RmtfsWindow = 0x280000,
    AstonX70RmtfsCoreFiles = 4, AstonX70RmtfsFiles = 6
};

typedef struct {uint8_t *bytes; uint32_t length;} AstonX70RmtfsSpan;
typedef struct {
    /* Private, disposable copies in fs1, fs2, fsc, fsg, oem_stanvbk, oem_dycnvbk order.
     * Core slots 0..3 are mandatory; slots 4..5 are optional ({NULL, 0} if absent).
     * Original storage stays outside this interface. No callbacks, DMA, or address translation. */
    AstonX70RmtfsSpan files[AstonX70RmtfsFiles], window;
    uint32_t bus_address; /* caller's 32-bit address token, never dereferenced */
} AstonX70RmtfsRam;

typedef struct {
    AstonX70RmtfsRam ram;
    QcomQrtr *router;
    uint32_t client, opened, granted, errors;
    uint32_t owner[AstonX70RmtfsFiles];
    uint32_t received, refused, lost, sync_ok;
    uint32_t last_refused;
    char refused_path[32];
    uint64_t read_sectors, written_sectors;
} AstonX70Rmtfs;

/* Single owner, set up once on a fresh MPSS IPCRTR link, before HELLO is
 * received. All buffers must stay private to the caller and survive the link.
 * All writes stay inside the volatile RAM copies; UFS is never modified.
 * The caller discards the working copies when the session is destroyed. */
int aston_x70_rmtfs_check(AstonX70Rmtfs *fs, const AstonX70RmtfsRam *ram, AstonX70RmtfsSpan owner);
int aston_x70_rmtfs_bind(AstonX70Rmtfs *fs, QcomQrtr *router, const AstonX70RmtfsRam *ram);
void aston_x70_rmtfs_reset(AstonX70Rmtfs *fs, uint32_t client);

#ifdef __cplusplus
}
#endif
#endif
