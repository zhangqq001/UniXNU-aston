/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Qualcomm SCM memory-protection assignment (QCOM_SCM_SVC_MP / QCOM_SCM_MP_ASSIGN)
 * descriptor builder for SM8550/X70 MPSS DSM and RMTFS regions. Pure C11 with no
 * kernel dependencies so host tests verify every byte offset and register value. */
#ifndef ASTON_X70_SCM_H
#define ASTON_X70_SCM_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define QCOM_SCM_SVC_MP 0x0cu
#define QCOM_SCM_MP_ASSIGN 0x16u
#define ASTON_X70_SCM_MP_ASSIGN_FN 0x42000c16u
#define ASTON_X70_SCM_MP_ASSIGN_ARGINFO 0x1117u

#define ASTON_X70_VMID_HLOS 0x3u
#define ASTON_X70_VMID_MSS_MSA 0xfu
#define ASTON_X70_PERM_RW 0x6u

#define ASTON_X70_SCM_MAX_OWNERS 4u
#define ASTON_X70_SCM_SRC_OFFSET 0u
#define ASTON_X70_SCM_MAP_OFFSET 64u
#define ASTON_X70_SCM_PERM_OFFSET 128u
#define ASTON_X70_SCM_EXT_OFFSET 256u
#define ASTON_X70_SCM_BLOCK_BYTES 320u

typedef struct {
    uint32_t function, arginfo;
    uint64_t x2, x3, x4, x5;
} AstonX70ScmCall;

int aston_x70_scm_assign(uint8_t *block, size_t capacity, uint64_t block_pa,
                         uint64_t mem_addr, uint64_t mem_size,
                         const uint32_t *src_vmids, unsigned src_count,
                         const uint32_t *dest_vmids, const uint32_t *dest_perms,
                         unsigned dest_count, AstonX70ScmCall *out);
int aston_x70_scm_assign_dsm(uint8_t *block, size_t capacity, uint64_t block_pa,
                             AstonX70ScmCall *out);
int aston_x70_scm_assign_rmtfs(uint8_t *block, size_t capacity, uint64_t block_pa,
                               uint64_t rmtfs_pa, AstonX70ScmCall *out);

#ifdef __cplusplus
}
#endif
#endif
