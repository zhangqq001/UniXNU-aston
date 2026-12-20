/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef ASTON_X70_RMTFS_H
#define ASTON_X70_RMTFS_H
#include "QcomQrtr.h"
#ifdef __cplusplus
extern "C" {
#endif

enum {
    AstonX70RmtfsService = 14, AstonX70RmtfsInstance = 1, AstonX70RmtfsPort = 0x4002,
    AstonX70RmtfsSector = 512, AstonX70RmtfsWindow = 0x280000, AstonX70RmtfsFiles = 4
};

typedef struct {uint8_t *bytes; uint32_t length;} AstonX70RmtfsSpan;
typedef struct {
    /* Private, disposable copies in fs1, fs2, fsc, fsg order. Original storage
     * stays outside this interface. No callbacks, DMA, or address translation. */
    AstonX70RmtfsSpan files[AstonX70RmtfsFiles], window;
    uint32_t bus_address; /* caller's 32-bit address token, never dereferenced */
} AstonX70RmtfsRam;

typedef struct {
    AstonX70RmtfsRam ram;
    QcomQrtr *router;
    uint32_t client, opened, granted[AstonX70RmtfsFiles], errors;
    uint32_t received, refused, lost, flush_refused;
    uint64_t read_sectors, written_sectors;
} AstonX70Rmtfs;

/* Single owner, set up once on a fresh MPSS IPCRTR link, before HELLO is
 * received. All buffers must stay private to the caller and survive the link.
 * This volatile backend cannot acknowledge durable writes or force sync.
 * The caller discards the working copies when the session is destroyed. */
int aston_x70_rmtfs_check(AstonX70Rmtfs *fs, const AstonX70RmtfsRam *ram, AstonX70RmtfsSpan owner);
int aston_x70_rmtfs_bind(AstonX70Rmtfs *fs, QcomQrtr *router, const AstonX70RmtfsRam *ram);
void aston_x70_rmtfs_reset(AstonX70Rmtfs *fs, uint32_t client);

#ifdef __cplusplus
}
#endif
#endif
