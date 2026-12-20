/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "AstonX70Firmware.h"
#include "QcomSmp2p.h"

/* PJE110 live DT reg cells, cross-checked with OnePlusOSS kalama.dtsi and
 * kalama-ipa.dtsi. The mpss_region@89800000 node actually starts at 0x8a800000.
 * ipa_fws uses ipa_gsi_mem. GPU ZAP starts immediately after this 40 KiB region. */
const AstonX70Region aston_x70_regions[AstonX70ImageCount] = {
    {"modem_a:modem_dtb", 0x9b000000, 0x00080000, 38, 0x9b000000, 0},
    {"modem_a:modem",     0x8a800000, 0x10800000,  4, 0x8a800000, 1},
    {"modem_a:ipa_fws",   0x9b090000, 0x0000a000, 15, 0,          1},
};

static int inside(uint64_t start, uint64_t length, uint64_t limit)
{
    return start <= limit && length <= limit - start;
}

static int overlap(uint64_t a, uint64_t n, uint64_t b, uint64_t m)
{
    return n && m && (a < b ? b - a < n : a - b < m);
}

int aston_x70_layout(unsigned which, QcomMdtImage *img, uint64_t bytes, QcomMdtRead read, void *ctx,
                     AstonX70Layout *layout)
{
    if (!layout) return QcomMdtReadError;
    *layout = (AstonX70Layout){0};
    if (which >= AstonX70ImageCount || bytes > 300u * 1024 * 1024) return QcomMdtOutside;
    int rc = qcom_mdt_parse(img, bytes, read, ctx);
    if (rc) return rc;
    const AstonX70Region *r = &aston_x70_regions[which];
    if (img->elf64 || img->relocatable != r->relocatable || img->min_address != r->first_address ||
        img->max_address <= img->min_address || qcom_mdt_span(img) > r->size) return QcomMdtOutside;
    if (img->hash <= 0 || img->segment[0].load || img->segment[0].file_offset ||
        !img->segment[img->hash].file_size || qcom_mdt_metadata_size(img) > 65536) return QcomMdtBadHeaders;

    AstonX70Layout next = {0};
    for (unsigned i = 0; i < img->count; ++i) {
        const QcomMdtSegment *s = &img->segment[i];
        if (s->file_size && !inside(s->file_offset, s->file_size, bytes)) return QcomMdtOutside;
        if (i && !s->load && (int)i != img->hash) return QcomMdtBadHeaders;
        for (unsigned j = 0; j < i; ++j) {
            const QcomMdtSegment *b = &img->segment[j];
            if (overlap(s->file_offset, s->file_size, b->file_offset, b->file_size) ||
                (s->load && b->load && overlap(s->address, s->memory_size, b->address, b->memory_size)))
                return QcomMdtBadHeaders;
        }
        if (!s->load) continue;
        uint64_t at = 0;
        if (!!(s->flags & QCOM_MDT_RELOCATABLE) != r->relocatable ||
            qcom_mdt_place(img, i, r->base, r->size, &at) ||
            !inside(at, s->memory_size, r->size)) return QcomMdtOutside;
        next.file_bytes += (uint32_t)s->file_size;
        ++next.loads;
    }
    if (!next.file_bytes) return QcomMdtNoSegments;
    next.span = (uint32_t)qcom_mdt_span(img);
    next.metadata = (uint32_t)qcom_mdt_metadata_size(img);
    *layout = next;
    return QcomMdtOk;
}

static void clear_bytes(uint8_t *p, uint32_t n)
{
    for (uint32_t i = 0; i < n; ++i) p[i] = 0;
}

int aston_x70_prepare(unsigned which, QcomMdtImage *img, uint64_t bytes, QcomMdtRead read, void *ctx,
                      const AstonX70Ram *ram, AstonX70Layout *layout)
{
    if (!layout) return QcomMdtReadError;
    *layout = (AstonX70Layout){0};
    if (!ram || !ram->image || !ram->metadata || !img || !read) return QcomMdtReadError;
    AstonX70Layout plan;
    int rc = aston_x70_layout(which, img, bytes, read, ctx, &plan);
    if (rc) return rc;
    if (ram->capacity < plan.span || ram->metadata_capacity < plan.metadata) return QcomMdtTooSmall;
    if ((uintptr_t)ram->image > UINTPTR_MAX - plan.span || (uintptr_t)ram->metadata > UINTPTR_MAX - plan.metadata ||
        overlap((uintptr_t)ram->image, plan.span, (uintptr_t)ram->metadata, plan.metadata)) return QcomMdtOutside;

    /* A 16 KiB page rounding here could touch GPU ZAP after the IPA area.
     * Clear only this image's span, including BSS and all inter-segment holes. */
    clear_bytes(ram->image, plan.span);
    rc = qcom_mdt_metadata(img, read, ctx, ram->metadata, plan.metadata);
    if (rc) goto failed;
    const AstonX70Region *r = &aston_x70_regions[which];
    for (unsigned i = 0; i < img->count; ++i) {
        const QcomMdtSegment *s = &img->segment[i];
        if (!s->load || !s->file_size) continue;
        uint64_t at = 0;
        rc = qcom_mdt_place(img, i, r->base, plan.span, &at);
        if (rc) goto failed;
        for (uint64_t done = 0; done < s->file_size;) {
            uint64_t left = s->file_size - done;
            size_t step = left > 65536 ? 65536 : (size_t)left;
            if (read(ctx, s->file_offset + done, ram->image + at + done, step)) {
                rc = QcomMdtReadError;
                goto failed;
            }
            done += step;
        }
    }
    *layout = plan;
    return QcomMdtOk;
failed:
    clear_bytes(ram->metadata, plan.metadata);
    clear_bytes(ram->image, plan.span);
    return rc;
}

int aston_x70_survey(const QcomSmem *smem, AstonX70Survey *survey)
{
    if (!smem || !smem->base || !survey) return QcomSmemBadPartition;
    *survey = (AstonX70Survey){0};
    QcomSmemPartition part;
    int rc = qcom_smem_partition(smem, QCOM_SMEM_HOST_APPS, AstonX70Peer, &part);
    if (rc) return rc;
    const uint16_t ids[] = {AstonX70Inbound, AstonX70Outbound, AstonX70Desc, AstonX70Tx, AstonX70Rx};
    const uint16_t minimum[] = {QCOM_SMP2P_ITEM_BYTES, QCOM_SMP2P_ITEM_BYTES, 32, 32, 32};
    for (unsigned i = 0; i < sizeof ids / sizeof ids[0]; ++i) {
        uint32_t at = 0, bytes = 0;
        rc = qcom_smem_find(smem, &part, ids[i], &at, &bytes);
        if (rc == QcomSmemMissing) continue;
        if (rc) return rc;
        if ((at & 3) || bytes < minimum[i] || !inside(at, bytes, smem->size)) return QcomSmemCorrupt;
        survey->items |= 1u << i;
        if (ids[i] != AstonX70Inbound) continue;
        QcomSmp2p view = {0};
        view.remote_pid = AstonX70Peer;
        view.in = (volatile uint32_t *)(smem->base + at);
        if (qcom_smp2p_check_in(view.in, 0, AstonX70Peer)) continue;
        int k = qcom_smp2p_find_in(&view, "slave-kernel");
        if (k >= 0) {survey->slave = qcom_smp2p_in_value(&view, k); survey->slave_present = 1;}
        k = qcom_smp2p_find_in(&view, "ipa");
        if (k >= 0) {survey->ipa = qcom_smp2p_in_value(&view, k); survey->ipa_present = 1;}
    }
    return 0;
}
