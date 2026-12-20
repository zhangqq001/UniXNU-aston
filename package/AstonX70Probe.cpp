// SPDX-License-Identifier: BSD-2-Clause-Patent
// One observation on the ADSP firmware reader's thread. All reads use the board's
// modem_a FAT volume and already mapped SMEM. No access to modemst, FSG or FSC.
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <kern/clock.h>
#include <libkern/c++/OSData.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include "AstonX70Firmware.h"
#include "AstonX70Memory.h"
#include "AstonX70Power.h"

extern "C" {
int sheng_fw_open(const char *path, void **handle, uint64_t *size);
int sheng_fw_read(void *handle, uint64_t offset, void *to, size_t length);
void sheng_fw_close(void *handle);
void aston_x70_probe(const QcomSmem *smem, unsigned mode);
void aston_x70_report_power(const AstonX70Power *plan, int lookup, unsigned flags, uint32_t driver);
bool aston_x70_ready_for_boot(void);
void aston_x70_publish_boot(const int32_t words[24]);
void aston_x70_publish_diag(const char *text);
extern uint64_t gPhysBase, gPhysSize;
int32_t native_aston_x70_stats[16];
int32_t native_aston_x70_memory[8];
int32_t native_aston_x70_power[7];
int32_t native_aston_x70_boot[24];
char native_aston_x70_diag[128];
}

// One retained reference, owned only by the board ADSP worker for the life of the node.
static IOService *powerEntry;

extern "C" bool aston_x70_ready_for_boot(void)
{
    return __atomic_load_n(&native_aston_x70_stats[0], __ATOMIC_ACQUIRE) == 1 &&
           native_aston_x70_stats[1] == 0 &&
           (native_aston_x70_stats[2] & ~0x0c) == 0 &&
           native_aston_x70_stats[5] == 0 &&
           native_aston_x70_stats[8] == 0 &&
           native_aston_x70_stats[11] == 0 &&
           native_aston_x70_memory[0] == 1 &&
           native_aston_x70_memory[1] == 0 &&
           native_aston_x70_memory[5] == 0x400000;
}

extern "C" void aston_x70_publish_boot(const int32_t words[24])
{
    if (!words) return;
    if (powerEntry) powerEntry->setProperty("AstonX70Boot", const_cast<int32_t *>(words), 24 * sizeof(int32_t));
    for (unsigned i = 1; i < 24; ++i) native_aston_x70_boot[i] = words[i];
    __atomic_store_n(&native_aston_x70_boot[0], words[0], __ATOMIC_RELEASE);
}

extern "C" void aston_x70_publish_diag(const char *text)
{
    if (!text) return;
    size_t i = 0;
    while (i < sizeof native_aston_x70_diag - 1 && text[i]) {
        native_aston_x70_diag[i] = text[i];
        ++i;
    }
    native_aston_x70_diag[i] = 0;
    if (powerEntry) powerEntry->setProperty("AstonX70Diag", native_aston_x70_diag);
}

extern "C" void aston_x70_report_power(const AstonX70Power *plan, int lookup, unsigned flags, uint32_t driver)
{
    QcomRpmhWrite preview[12] = {};
    const int count = lookup ? 0 : aston_x70_power_request(plan, flags, driver, preview, 12);
    int32_t words[] = {1, lookup, (int32_t)plan->indices[0], (int32_t)plan->indices[1],
                       (int32_t)plan->levels[0], (int32_t)plan->levels[1], (int32_t)flags, count};
    if (powerEntry) powerEntry->setProperty("AstonX70Power", words, sizeof words);
    // Only flags and preview status change after the first sample. Publish
    // both in one word for the log reader. No physical addresses are logged.
    int32_t *p = native_aston_x70_power;
    if (!__atomic_load_n(p, __ATOMIC_RELAXED)) {
        for (unsigned i = 1; i < 6; ++i) p[i] = words[i];
    }
    __atomic_store_n(p + 6, (int32_t)(flags | (uint32_t)(uint16_t)count << 16), __ATOMIC_RELEASE);
    __atomic_store_n(p, 1, __ATOMIC_RELEASE);
}

static void memorySurvey()
{
    unsigned policy = 0, option = 1;
    if (PE_parse_boot_argn("outside-bs", &option, sizeof option) && !option) policy |= 1;
    option = 1;
    if (PE_parse_boot_argn("outside-splash-tail", &option, sizeof option) && !option) policy |= 2;
    IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    OSData *map = chosen ? OSDynamicCast(OSData, chosen->getProperty("darwinboot-memory-outside")) : nullptr;
    OSData *keep = chosen ? OSDynamicCast(OSData, chosen->getProperty("darwinboot-memory-outside-kept")) : nullptr;
    AstonX70Memory state = {};
    int rc = aston_x70_memory(map ? map->getBytesNoCopy() : nullptr, map ? map->getLength() : 0,
                              keep ? keep->getBytesNoCopy() : nullptr, keep ? keep->getLength() : 0,
                              gPhysBase, gPhysSize, policy, &state);
    OSSafeReleaseNULL(chosen);
    // Only counters. Never publish the physical map or use it to access RAM during the survey.
    int32_t *m = native_aston_x70_memory;
    m[0] = 1; m[1] = rc;
    m[2] = (int32_t)state.ranges; m[3] = (int32_t)state.low_ranges;
    m[4] = (int32_t)(state.low_bytes >> 16); m[5] = (int32_t)state.matched;
    m[6] = (int32_t)state.kept; m[7] = (int32_t)state.policy;
}

extern "C" void aston_x70_probe(const QcomSmem *smem, unsigned mode)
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
    if (mode == 2) memorySurvey();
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
    IOService *entry = new IOService;
    IOService *parent = IOService::getServiceRoot();
    if (entry && parent && entry->init()) {
        entry->setName("AstonX70");
        if (mode == 2 && !entry->setProperty("AstonX70Memory", native_aston_x70_memory,
                                              sizeof native_aston_x70_memory)) snapshot[15] = EIO;
        if (!entry->setProperty("AstonX70Stats", snapshot, sizeof snapshot) ||
            !entry->attach(parent)) snapshot[15] = EIO;
        else {
            entry->registerService();
            if (mode == 2) {powerEntry = entry; entry = nullptr;}
        }
    } else snapshot[15] = ENXIO;
    if (entry) entry->release();
    for (unsigned i = 1; i < 16; ++i) native_aston_x70_stats[i] = snapshot[i];
    __atomic_store_n(&native_aston_x70_stats[0], snapshot[0], __ATOMIC_RELEASE);
}
