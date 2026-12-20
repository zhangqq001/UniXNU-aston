/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "AstonX70Memory.h"
#include "AstonX70Firmware.h"

static uint64_t word64(const uint8_t *p)
{
    uint64_t v = 0;
    for (unsigned i = 0; i < 8; ++i) v |= (uint64_t)p[i] << (i * 8);
    return v;
}

static int intersects(uint64_t base, uint64_t end, uint64_t other, uint64_t other_end)
{
    return base < other_end && other < end;
}

int aston_x70_memory(const void *ranges, size_t bytes, const void *kept, size_t kept_bytes,
                     uint64_t kernel_base, uint64_t kernel_bytes, unsigned policy, AstonX70Memory *result)
{
    const uint64_t pool = AstonX70PoolBase, end = pool + AstonX70PoolBytes;
    const uint64_t audio = AstonX70AudioBase, audio_end = audio + AstonX70AudioBytes;
    if (!result) return AstonX70MapMalformed;
    *result = (AstonX70Memory){.policy = policy};
    if (policy != 3) return AstonX70MapPolicy;
    if (!ranges || !bytes) return AstonX70NoMap;
    if (bytes > 64 * 16 || (bytes & 15) || !kernel_base || !kernel_bytes || kernel_bytes > UINT64_MAX - kernel_base)
        return AstonX70MapMalformed;
    if (intersects(pool, end, kernel_base, kernel_base + kernel_bytes) ||
        intersects(pool, end, audio, audio_end) || end > AstonX70DsmBase) return AstonX70KernelOverlap;
    /* Both entries are explicit. Never use the audio buffer, a stock reserved
     * range or a gap inferred from adjacent descriptors as a fallback. */
    const uint8_t *k = kept;
    if (!k || kept_bytes != 32 || word64(k) != audio || word64(k + 8) != AstonX70AudioBytes ||
        word64(k + 16) != pool || word64(k + 24) != AstonX70PoolBytes) return AstonX70NotKept;
    result->kept = 1;
    const uint8_t *p = ranges;
    uint64_t last = 0;
    unsigned finished = 0, match = 0;
    for (size_t off = 0; off < bytes; off += 16) {
        uint64_t a = word64(p + off), n = word64(p + off + 8);
        if (!a && !n) {finished = 1; continue;}
        /* With outside-bs=0 the pinned loader only includes conventional
         * runs, rounded to 64 KiB, at least 1 MiB. No data after padding. */
        if (finished || a < last || n < 0x100000 || ((a | n) & 0xffff) ||
            n > UINT64_MAX - a) return AstonX70MapMalformed;
        last = a + n;
        if (intersects(a, last, kernel_base, kernel_base + kernel_bytes)) return AstonX70KernelOverlap;
        ++result->ranges;
        uint64_t lo = a > 0x80000000ULL ? a : 0x80000000ULL;
        uint64_t hi = last < 0x100000000ULL ? last : 0x100000000ULL;
        if (lo < hi) {
            ++result->low_ranges;
            result->low_bytes += (uint32_t)(hi - lo);
        }
        if (a <= pool && end <= last) match = 1;
    }
    if (!result->ranges) return AstonX70NoMap;
    if (!match) return AstonX70NotFree;
    result->matched = AstonX70PoolBytes;
    return 0;
}
