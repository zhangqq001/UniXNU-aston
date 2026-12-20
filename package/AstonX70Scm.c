/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "AstonX70Scm.h"
#include "AstonX70Firmware.h"
#include "AstonX70Memory.h"
#include "AstonX70Rmtfs.h"

static void put32(uint8_t *p, uint32_t v)
{
    for (unsigned i = 0; i < 4; ++i) p[i] = (uint8_t)(v >> (8 * i));
}

static void put64(uint8_t *p, uint64_t v)
{
    for (unsigned i = 0; i < 8; ++i) p[i] = (uint8_t)(v >> (8 * i));
}

int aston_x70_scm_assign(uint8_t *block, size_t capacity, uint64_t block_pa,
                         uint64_t mem_addr, uint64_t mem_size,
                         const uint32_t *src_vmids, unsigned src_count,
                         const uint32_t *dest_vmids, const uint32_t *dest_perms,
                         unsigned dest_count, AstonX70ScmCall *out)
{
    if (!out) return -1;
    *out = (AstonX70ScmCall){0};
    if (!block || capacity < ASTON_X70_SCM_BLOCK_BYTES || !src_vmids || !dest_vmids || !dest_perms)
        return -1;
    if ((block_pa & 63u) || !block_pa || block_pa > UINT64_MAX - ASTON_X70_SCM_BLOCK_BYTES ||
        block_pa + ASTON_X70_SCM_BLOCK_BYTES > (UINT64_C(1) << 32))
        return -1;
    if (!src_count || src_count > ASTON_X70_SCM_MAX_OWNERS ||
        !dest_count || dest_count > ASTON_X70_SCM_MAX_OWNERS)
        return -1;
    if (!mem_addr || !mem_size || ((mem_addr | mem_size) & 0xfffu) || mem_size > UINT64_MAX - mem_addr)
        return -1;

    for (unsigned i = 0; i < ASTON_X70_SCM_BLOCK_BYTES; ++i) block[i] = 0;

    uint8_t *src = block + ASTON_X70_SCM_SRC_OFFSET;
    for (unsigned i = 0; i < src_count; ++i) put32(src + i * 4, src_vmids[i]);

    uint8_t *map = block + ASTON_X70_SCM_MAP_OFFSET;
    put64(map, mem_addr);
    put64(map + 8, mem_size);

    uint8_t *perm = block + ASTON_X70_SCM_PERM_OFFSET;
    for (unsigned i = 0; i < dest_count; ++i) {
        put32(perm + i * 24, dest_vmids[i]);
        put32(perm + i * 24 + 4, dest_perms[i]);
    }

    uint8_t *ext = block + ASTON_X70_SCM_EXT_OFFSET;
    put64(ext, (uint64_t)src_count * 4u);
    put64(ext + 8, block_pa + ASTON_X70_SCM_PERM_OFFSET);
    put64(ext + 16, (uint64_t)dest_count * 24u);

    out->function = ASTON_X70_SCM_MP_ASSIGN_FN;
    out->arginfo = ASTON_X70_SCM_MP_ASSIGN_ARGINFO;
    out->x2 = block_pa + ASTON_X70_SCM_MAP_OFFSET;
    out->x3 = 16u;
    out->x4 = block_pa + ASTON_X70_SCM_SRC_OFFSET;
    out->x5 = block_pa + ASTON_X70_SCM_EXT_OFFSET;
    return 0;
}

int aston_x70_scm_assign_dsm(uint8_t *block, size_t capacity, uint64_t block_pa,
                             AstonX70ScmCall *out)
{
    const uint32_t src = ASTON_X70_VMID_HLOS;
    const uint32_t dst = ASTON_X70_VMID_MSS_MSA;
    const uint32_t perm = ASTON_X70_PERM_RW;
    return aston_x70_scm_assign(block, capacity, block_pa,
                                AstonX70DsmBase, AstonX70DsmSize,
                                &src, 1, &dst, &perm, 1, out);
}

int aston_x70_scm_assign_rmtfs(uint8_t *block, size_t capacity, uint64_t block_pa,
                               uint64_t rmtfs_pa, AstonX70ScmCall *out)
{
    if (!out) return -1;
    *out = (AstonX70ScmCall){0};
    if (rmtfs_pa < AstonX70PoolBase || rmtfs_pa > AstonX70PoolBase + AstonX70PoolBytes ||
        AstonX70RmtfsWindow > AstonX70PoolBase + AstonX70PoolBytes - rmtfs_pa)
        return -1;
    const uint32_t src = ASTON_X70_VMID_HLOS;
    const uint32_t dst[2] = {ASTON_X70_VMID_HLOS, ASTON_X70_VMID_MSS_MSA};
    const uint32_t perm[2] = {ASTON_X70_PERM_RW, ASTON_X70_PERM_RW};
    return aston_x70_scm_assign(block, capacity, block_pa,
                                rmtfs_pa, AstonX70RmtfsWindow,
                                &src, 1, dst, perm, 2, out);
}
