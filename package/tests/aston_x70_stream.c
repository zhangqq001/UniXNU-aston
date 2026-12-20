// SPDX-License-Identifier: BSD-2-Clause-Patent
// Optional host test. Read each region in board order from stdin. For each
// region expect the nonempty .bNN pieces in order, then the stock .mdt.
// No firmware bytes, addresses from the wire or file names are logged.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../AstonX70Firmware.h"

#define REQUIRE(x) do {if (!(x)) {fprintf(stderr, "stream check failed at %d\n", __LINE__); exit(1);}} while (0)
#define GUARD 16384u
typedef struct {
    QcomMdtSplit split;
    uint8_t *piece[QCOM_MDT_MAX_SEGMENTS];
    size_t largest;
    unsigned transfers;
} Source;
static int read_piece(void *p, unsigned i, uint64_t off, void *out, size_t n)
{
    Source *src = p;
    if (i >= src->split.count || !src->piece[i] || off > src->split.piece[i].size ||
        n > src->split.piece[i].size - off || n > 65536) return -1;
    memcpy(out, src->piece[i] + off, n);
    if (n > src->largest) src->largest = n;
    ++src->transfers;
    return 0;
}
static int joined(void *p, uint64_t off, void *out, size_t n)
{
    Source *src = p;
    return qcom_mdt_split_read(&src->split, read_piece, p, off, out, n);
}
static void expect(const uint8_t *ptr, size_t len, uint8_t value)
{
    for (size_t i = 0; i < len; ++i) REQUIRE(ptr[i] == value);
}
static void test(unsigned which)
{
    const AstonX70Region *r = &aston_x70_regions[which];
    Source source = {0};
    uint8_t header[52 + 32 * QCOM_MDT_MAX_SEGMENTS];
    REQUIRE(fread(header, 1, 52, stdin) == 52);
    REQUIRE(!memcmp(header, "\177ELF\001\001", 6) && !memcmp(header + 28, "\064\000\000\000", 4));
    REQUIRE(header[42] == 32 && !header[43] && header[44] && header[44] <= QCOM_MDT_MAX_SEGMENTS && !header[45]);
    size_t phbytes = 32u * header[44];
    REQUIRE(fread(header + 52, 1, phbytes, stdin) == phbytes);
    REQUIRE(!qcom_mdt_split(&source.split, header, 52 + phbytes));
    REQUIRE(source.split.piece[0].size == 52 + phbytes);
    source.piece[0] = header;
    QcomMdtImage img;
    AstonX70Layout expected, result;
    REQUIRE(!aston_x70_layout(which, &img, source.split.size, joined, &source, &expected));
    unsigned pieces = 1;
    for (unsigned i = 1; i < source.split.count; ++i) {
        size_t size = source.split.piece[i].size;
        if (!size) continue;
        REQUIRE(size <= r->size + 65536u);
        source.piece[i] = malloc(size);
        REQUIRE(source.piece[i] && fread(source.piece[i], 1, size, stdin) == size);
        ++pieces;
    }
    uint8_t *stock = malloc(expected.metadata);
    REQUIRE(stock && fread(stock, 1, expected.metadata, stdin) == expected.metadata);
    uint8_t *data = malloc(r->size + 2u * GUARD);
    uint8_t *meta = malloc(expected.metadata + 2u * GUARD);
    REQUIRE(data && meta);
    memset(data, 0x5a, r->size + 2u * GUARD);
    memset(meta, 0xa5, expected.metadata + 2u * GUARD);
    AstonX70Ram ram = {data + GUARD, meta + GUARD, r->size, expected.metadata};
    REQUIRE(!aston_x70_prepare(which, &img, source.split.size, joined, &source, &ram, &result));
    REQUIRE(result.span == expected.span && result.metadata == expected.metadata);
    REQUIRE(!memcmp(ram.metadata, stock, result.metadata));
    expect(data, GUARD, 0x5a);
    expect(ram.image + result.span, r->size - result.span + GUARD, 0x5a);
    expect(meta, GUARD, 0xa5);
    expect(ram.metadata + result.metadata, GUARD, 0xa5);
    /* Compare each load independently and check the gaps in address order. */
    uint32_t cursor = 0, total = 0;
    for (unsigned k = 0; k < result.loads; ++k) {
        unsigned index = img.count;
        uint64_t start = UINT64_MAX;
        for (unsigned i = 0; i < img.count; ++i) {
            if (!img.segment[i].load) continue;
            uint64_t off = img.segment[i].address - r->first_address;
            if (off >= cursor && off < start) {index = i; start = off;}
        }
        REQUIRE(index < img.count && start <= result.span);
        QcomMdtSegment *s = &img.segment[index];
        REQUIRE(s->file_size <= s->memory_size && s->memory_size <= result.span - start);
        expect(ram.image + cursor, start - cursor, 0);
        if (s->file_size) REQUIRE(!memcmp(ram.image + start, source.piece[index], s->file_size));
        expect(ram.image + start + s->file_size, s->memory_size - s->file_size, 0);
        cursor = (uint32_t)(start + s->memory_size);
        total += (uint32_t)s->file_size;
    }
    expect(ram.image + cursor, result.span - cursor, 0);
    REQUIRE(total == result.file_bytes);
    printf("PASS PAS %u, pieces %u, loads %u, compared %u bytes, MDT %u identical, zero fill %u, reads %u, max %zu, guards OK\n",
           r->pas, pieces, result.loads, total, result.metadata, result.span - total, source.transfers, source.largest);
    for (unsigned i = 1; i < source.split.count; ++i) free(source.piece[i]);
    free(stock); free(data); free(meta);
}
int main(void)
{
    for (unsigned i = 0; i < AstonX70ImageCount; ++i) test(i);
    REQUIRE(fgetc(stdin) == EOF && !ferror(stdin));
    return 0;
}
