/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef ASTON_X70_MEMORY_H
#define ASTON_X70_MEMORY_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

enum {
    AstonX70PoolBase = 0xd1000000u, AstonX70PoolBytes = 0x00400000,
    AstonX70AudioBase = 0xd0000000u, AstonX70AudioBytes = 0x10000,
    AstonX70MetadataSlot = 0x10000,
    AstonX70NoMap = -1, AstonX70MapMalformed = -2, AstonX70MapPolicy = -3,
    AstonX70NotKept = -4, AstonX70KernelOverlap = -5, AstonX70NotFree = -6
};
typedef struct {
    uint32_t ranges, low_ranges, low_bytes, matched, kept, policy;
} AstonX70Memory;

/* Validate a snapshot of the DarwinBoot handoff. Both properties contain LE64
 * base/length pairs. The firmware reports conventional memory outside XNU's
 * allocation. The board separately excludes the audio and MPSS slots from VM.
 * This routine never maps a physical address or modifies those ranges. */
int aston_x70_memory(const void *ranges, size_t bytes, const void *kept, size_t kept_bytes,
                     uint64_t kernel_base, uint64_t kernel_bytes, unsigned policy, AstonX70Memory *result);

#ifdef __cplusplus
}
#endif
#endif
