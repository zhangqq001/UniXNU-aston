// SPDX-License-Identifier: BSD-2-Clause-Patent
// One observation on the ADSP firmware reader's thread. All reads use the board's
// modem_a FAT volume and already mapped SMEM. No access to modemst, FSG or FSC.
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <kern/clock.h>
#include <sys/errno.h>
#include "AstonX70Firmware.h"

extern "C" {
int sheng_fw_open(const char *path, void **handle, uint64_t *size);
int sheng_fw_read(void *handle, uint64_t offset, void *to, size_t length);
void sheng_fw_close(void *handle);
void aston_x70_probe(const QcomSmem *smem);
int32_t native_aston_x70_stats[16];
}

extern "C" void aston_x70_probe(const QcomSmem *smem)
{
    if (__atomic_load_n(&native_aston_x70_stats[0], __ATOMIC_ACQUIRE)) return;
    uint64_t began = mach_absolute_time();
    AstonX70Survey survey = {};
    int32_t snapshot[16] = {};
    snapshot[0] = 1;  // schema. Words 1..4: SMEM result, item mask and optional inbound state bits.
    snapshot[1] = aston_x70_survey(smem, &survey);
    snapshot[2] = (int32_t)survey.items;
    snapshot[3] = survey.slave_present ? (int32_t)survey.slave : -1;
    snapshot[4] = survey.ipa_present ? (int32_t)survey.ipa : -1;
    auto *scratch = static_cast<QcomMdtImage *>(IOMallocData(sizeof(QcomMdtImage)));
    for (unsigned i = 0; i < AstonX70ImageCount; ++i) {
        uint64_t bytes = 0;
        void *file = nullptr;
        AstonX70Layout layout = {};
        int rc = scratch ? sheng_fw_open(aston_x70_regions[i].name, &file, &bytes) : ENOMEM;
        if (!rc) {
            rc = aston_x70_layout(i, scratch, bytes, sheng_fw_read, file, &layout);
            sheng_fw_close(file);
        }
        // Positive errno from open, negative QcomMdt error from a layout check.
        snapshot[5 + 3*i] = rc;
        snapshot[6 + 3*i] = (int32_t)layout.loads;
        snapshot[7 + 3*i] = (int32_t)layout.span;
    }
    if (scratch) IOFreeData(scratch, sizeof(QcomMdtImage));
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time() - began, &ns);
    snapshot[14] = (int32_t)(ns / 1000000);
    // This is a diagnostic entry only. Do not publish AppleBaseband or a mobile network interface.
    IORegistryEntry *entry = new IORegistryEntry;
    IORegistryEntry *parent = IOService::getPlatform();
    if (entry && parent && entry->init()) {
        entry->setName("AstonX70");
        if (!entry->setProperty("AstonX70Stats", snapshot, sizeof snapshot) ||
            !entry->attachToParent(parent, gIOServicePlane)) snapshot[15] = EIO;
    } else snapshot[15] = ENXIO;
    if (entry) entry->release();
    for (unsigned i = 1; i < 16; ++i) native_aston_x70_stats[i] = snapshot[i];
    __atomic_store_n(&native_aston_x70_stats[0], snapshot[0], __ATOMIC_RELEASE);
}
