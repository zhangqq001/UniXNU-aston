// SPDX-License-Identifier: BSD-2-Clause-Patent
// Optional local verification on PJE110 .b00 files and decimal piece lengths,
// one line per program header including BSS (zero). No firmware payload required.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../AstonX70Firmware.h"

typedef struct {uint8_t data[65536]; size_t size;} Header;
static int read_header(void *context, uint64_t offset, void *out, size_t n)
{
    Header *h = context;
    if (offset > h->size || n > h->size - offset) return -1;
    memcpy(out, h->data + offset, n);
    return 0;
}

static int check(const char *directory, unsigned which)
{
    const AstonX70Region *region = &aston_x70_regions[which];
    const char *name = strchr(region->name, ':') + 1;
    char path[1024];
    if (snprintf(path, sizeof path, "%s/%s.b00", directory, name) >= (int)sizeof path) return 1;
    FILE *f = fopen(path, "rb");
    if (!f) return 2;
    Header header;
    header.size = fread(header.data, 1, sizeof header.data, f);
    int too_big = ferror(f) || !feof(f);
    fclose(f);
    QcomMdtSplit split;
    if (too_big || qcom_mdt_split(&split, header.data, header.size) || split.piece[0].size != header.size) return 3;
    if (snprintf(path, sizeof path, "%s/%s.sizes", directory, name) >= (int)sizeof path) return 4;
    f = fopen(path, "r");
    if (!f) return 5;
    unsigned pieces = 0;
    for (uint32_t i = 0; i < split.count; ++i) {
        unsigned long long n;
        if (fscanf(f, "%llu", &n) != 1 || n != split.piece[i].size) {fclose(f); return 6;}
        if (n) ++pieces;
    }
    char extra;
    int unexpected = fscanf(f, " %c", &extra) != EOF || ferror(f);
    fclose(f);
    if (unexpected) return 7;
    QcomMdtImage img;
    AstonX70Layout layout;
    int rc = aston_x70_layout(which, &img, split.size, read_header, &header, &layout);
    if (rc) return rc;
    for (unsigned other = 0; other < AstonX70ImageCount; ++other) {
        AstonX70Layout dummy;
        if (other != which && !aston_x70_layout(other, &img, split.size, read_header, &header, &dummy)) return 8;
    }
    printf("PASS %s PAS %u, %u pieces, %u loads, %u bytes, span 0x%x/0x%x, metadata %u\n",
           name, region->pas, pieces, layout.loads, layout.file_bytes, layout.span, region->size, layout.metadata);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc != 2) return 1;
    for (unsigned i = 0; i < AstonX70ImageCount; ++i) {
        int rc = check(argv[1], i);
        if (rc) {fprintf(stderr, "image %u, layout error %d\n", i, rc); return 1;}
    }
    return 0;
}
