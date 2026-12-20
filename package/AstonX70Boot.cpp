// SPDX-License-Identifier: BSD-2-Clause-Patent
// Phase 1 X70 MPSS cold boot on OnePlus Ace 3 (PJE110, SM8550).
// Runs on its own kernel thread after the passive survey, low-memory check, and
// ADSP handover have all passed. Preloads modemst1/modemst2/fsc/fsg read-only
// into disposable RAM copies (zero UFS writes), assigns DSM and RMTFS memory
// via SCM MP_ASSIGN, boots modem_dtb (PAS 38) and modem (PAS 4) from modem_a,
// brings up SMP2P/GLINK/QRTR/RMTFS, and runs read-only QMI GET diagnostics.
// CommCenter remains isolated; no AppleBaseband interface is published here.
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <sys/errno.h>
extern "C" {
#include "AstonX70Edge.h"
#include "AstonX70Firmware.h"
#include "AstonX70Memory.h"
#include "AstonX70Power.h"
#include "AstonX70Rmtfs.h"
#include "AstonX70Scm.h"
#include "QcomScm.h"
int sheng_fw_open(const char *path, void **handle, uint64_t *size);
int sheng_fw_read(void *handle, uint64_t offset, void *to, size_t length);
void sheng_fw_close(void *handle);
int native_ufs_part_find(const char *name, uint32_t *lun, uint64_t *first, uint64_t *blocks) __attribute__((weak_import));
int native_ufs_part_read(uint32_t lun, uint64_t lba, uint32_t blocks, void *dst) __attribute__((weak_import));
int sheng_adsp_modem_power(const AstonX70Power *plan, int enable);
int sheng_adsp_smem_lock(void);
void sheng_adsp_smem_unlock(void);
void sheng_adsp_ipcc_ring(uint32_t client, uint32_t signal);
void sheng_adsp_ipcc_attach_mpss(void (*wake_fn)(uint32_t bits));
bool aston_x70_ready_for_boot(void);
void aston_x70_publish_boot(const int32_t words[24]);
void aston_x70_publish_diag(const char *text);
void aston_x70_boot_start(const QcomSmem *smem, const AstonX70Power *plan);
}

namespace {
enum BootStage {
    StInit = 1, StNvLoaded = 2, StLowMapped = 3, StDsmAssigned = 4, StRmtfsAssigned = 5,
    StEdgePrepared = 6, StPowered = 7, StDtbBooted = 8, StMpssLoaded = 9, StMpssStarted = 10,
    StReady = 11, StLive = 12, StSampled = 13,
};

// Disjoint slices inside PJE110's verified 4 MiB conventional low-memory pool.
constexpr uint64_t kMetaPa = AstonX70PoolBase;
constexpr uint64_t kMetaSize = 0x10000;
constexpr uint64_t kScmPa = AstonX70PoolBase + 0x10000;
constexpr uint64_t kScmSize = 0x1000;
constexpr uint64_t kRmtfsPa = AstonX70PoolBase + 0x80000;
constexpr uint64_t kRmtfsSize = AstonX70RmtfsWindow;
constexpr uint64_t kMaxNvBytes = 32u * 1024 * 1024;
constexpr uint16_t kSmemSsrReasonMss0 = 611;

struct Window {
    IOMemoryMap *map;
    uint8_t *va;
};

struct BootState {
    QcomSmem smem;
    AstonX70Power plan;
    Window meta, scm, rmtfsWin;
    uint8_t *nvBuf[AstonX70RmtfsFiles];
    uint32_t nvLen[AstonX70RmtfsFiles];
    AstonX70Edge *edge;
    AstonX70Rmtfs *rmtfs;
    uint8_t *rxStorage;
    volatile uint32_t pending;
    int32_t words[24];
    int32_t lastWords[24];
    bool started;
    bool mpssAuthAttempted;
    bool powerHeld;
    bool handoverReleased;
    bool everLive;
    uint32_t lastLinkFlags;
    uint32_t maxRemote;
    char lastDiag[128];
};

BootState gBoot;

uint64_t nowMs() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ULL;
}

void cleanToPoc(const void *start, size_t length) {
    uint64_t ctr = 0;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const uintptr_t line = static_cast<uintptr_t>(4) << ((ctr >> 16) & 15);
    const uintptr_t base = reinterpret_cast<uintptr_t>(start) & ~(line - 1);
    const uintptr_t end = reinterpret_cast<uintptr_t>(start) + length;
    for (uintptr_t a = base; a < end; a += line)
        __asm__ volatile("dc civac, %0" :: "r"(a) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

bool mapWc(Window &w, uint64_t pa, uint64_t size) {
    IODeviceMemory *mem = IODeviceMemory::withRange(pa, size);
    w.map = mem ? mem->map(kIOMapAnywhere | kIOMapWriteCombineCache) : nullptr;
    if (mem) mem->release();
    w.va = w.map ? reinterpret_cast<uint8_t *>(w.map->getVirtualAddress()) : nullptr;
    return w.va != nullptr;
}

void unmapWindow(Window &w) {
    if (w.map) w.map->release();
    w = {};
}

void flushWords() {
    bool changed = false;
    for (unsigned i = 0; i < 24; ++i) {
        if (gBoot.words[i] != gBoot.lastWords[i]) changed = true;
    }
    if (!changed) return;
    for (unsigned i = 0; i < 24; ++i) gBoot.lastWords[i] = gBoot.words[i];
    aston_x70_publish_boot(gBoot.words);
}

void setStage(int stage) {
    gBoot.words[0] = 1;
    gBoot.words[1] = stage;
    gBoot.words[2] = 0;
    flushWords();
}

void failStage(int stage, int error) {
    gBoot.words[0] = 1;
    gBoot.words[1] = -stage;
    gBoot.words[2] = error;
    flushWords();
}

struct ScmResult {
    int64_t x0;
    uint64_t x1;
};

ScmResult smcCall(uint32_t fn, uint32_t arginfo, uint64_t a, uint64_t b, uint64_t c, uint64_t d) {
    ScmResult result = {-1, 0};
    for (unsigned busy = 0; busy < 20; ++busy) {
        uint64_t function = fn, session = 0;
        unsigned resumes = 0;
        for (;;) {
            register uint64_t x0 __asm__("x0") = function;
            register uint64_t x1 __asm__("x1") = arginfo;
            register uint64_t x2 __asm__("x2") = a;
            register uint64_t x3 __asm__("x3") = b;
            register uint64_t x4 __asm__("x4") = c;
            register uint64_t x5 __asm__("x5") = d;
            register uint64_t x6 __asm__("x6") = session;
            register uint64_t x7 __asm__("x7") = 0;
            __asm__ volatile("smc #0"
                             : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7)
                             :: "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
            result = {static_cast<int64_t>(x0), x1};
            if (static_cast<int64_t>(x0) != QCOM_SCM_INTERRUPTED || ++resumes > 100000) break;
            function = QCOM_SCM_INTERRUPTED;
            session = x6;
        }
        if (result.x0 != QCOM_SCM_V2_EBUSY) break;
        IOSleep(30);
    }
    gBoot.words[3] = static_cast<int32_t>(fn);
    gBoot.words[4] = static_cast<int32_t>(result.x0);
    gBoot.words[5] = static_cast<int32_t>(result.x1);
    flushWords();
    return result;
}

bool scmOk(const ScmResult &r) {
    return r.x0 == 0 && r.x1 == 0;
}

void wakeFromIrq(uint32_t bits) {
    __atomic_fetch_or(&gBoot.pending, bits, __ATOMIC_RELEASE);
    thread_wakeup((event_t)&gBoot.pending);
}

uint32_t waitEvents(uint32_t ms) {
    uint32_t bits = __atomic_exchange_n(&gBoot.pending, 0, __ATOMIC_ACQ_REL);
    if (bits) return bits;
    assert_wait_timeout((event_t)&gBoot.pending, THREAD_UNINT, ms, kMillisecondScale);
    bits = __atomic_exchange_n(&gBoot.pending, 0, __ATOMIC_ACQ_REL);
    if (bits) {
        clear_wait(current_thread(), THREAD_AWAKENED);
        return bits;
    }
    thread_block(THREAD_CONTINUE_NULL);
    return __atomic_exchange_n(&gBoot.pending, 0, __ATOMIC_ACQ_REL);
}

void ringCb(void *, uint32_t client, uint32_t signal) {
    sheng_adsp_ipcc_ring(client, signal);
}

int loadNvReadOnly() {
    static const char *const names[AstonX70RmtfsFiles] = {
        "modemst1", "modemst2", "fsc", "fsg", "oem_stanvbk", "oem_dycnvbk"
    };
    if (!native_ufs_part_find || !native_ufs_part_read) return ENXIO;
    uint32_t mask = 0;
    for (unsigned i = 0; i < AstonX70RmtfsFiles; ++i) {
        const bool optional = i >= AstonX70RmtfsCoreFiles;
        uint32_t lun = 0;
        uint64_t first = 0, blocks = 0;
        if (!native_ufs_part_find(names[i], &lun, &first, &blocks) || !blocks) {
            if (optional) continue;
            return ENOENT;
        }
        const uint64_t bytes = blocks * 4096ULL;
        if (bytes > kMaxNvBytes) {
            if (optional) continue;
            return EFBIG;
        }
        uint8_t *buf = static_cast<uint8_t *>(IOMallocData(static_cast<vm_size_t>(bytes)));
        if (!buf) {
            if (optional) continue;
            return ENOMEM;
        }
        bool ok = true;
        for (uint64_t done = 0; done < blocks;) {
            const uint32_t chunk = (blocks - done) > 64 ? 64u : static_cast<uint32_t>(blocks - done);
            if (!native_ufs_part_read(lun, first + done, chunk, buf + done * 4096ULL)) {
                ok = false;
                break;
            }
            done += chunk;
        }
        if (!ok) {
            IOFreeData(buf, static_cast<vm_size_t>(bytes));
            if (optional) continue;
            return EIO;
        }
        gBoot.nvBuf[i] = buf;
        gBoot.nvLen[i] = static_cast<uint32_t>(bytes);
        mask |= 1u << i;
    }
    gBoot.words[6] |= static_cast<int32_t>(mask << 4);
    flushWords();
    return 0;
}

int stageImage(unsigned which, QcomMdtImage *scratch, AstonX70Layout *out) {
    const AstonX70Region &r = aston_x70_regions[which];
    Window carveout = {};
    if (!mapWc(carveout, r.base, r.size)) return ENOMEM;
    void *file = nullptr;
    uint64_t bytes = 0;
    int rc = sheng_fw_open(r.name, &file, &bytes);
    if (!rc) {
        AstonX70Ram ram = {carveout.va, gBoot.meta.va, r.size, kMetaSize};
        rc = aston_x70_prepare(which, scratch, bytes, sheng_fw_read, file, &ram, out);
        sheng_fw_close(file);
    }
    if (!rc) {
        cleanToPoc(gBoot.meta.va, out->metadata);
        __asm__ volatile("dsb sy" ::: "memory");
    }
    unmapWindow(carveout);
    return rc;
}

void cleanupBeforeStart() {
    if (gBoot.powerHeld) {
        sheng_adsp_modem_power(&gBoot.plan, 0);
        gBoot.powerHeld = false;
    }
    if (gBoot.edge) {
        aston_x70_edge_stop(gBoot.edge);
        sheng_adsp_ipcc_attach_mpss(nullptr);
    }
    unmapWindow(gBoot.rmtfsWin);
    unmapWindow(gBoot.scm);
    unmapWindow(gBoot.meta);
    if (gBoot.rxStorage) {
        IOFreeData(gBoot.rxStorage, AstonX70IntentBytes * AstonX70Intents);
        gBoot.rxStorage = nullptr;
    }
    if (gBoot.rmtfs) {
        IOFreeData(gBoot.rmtfs, sizeof(AstonX70Rmtfs));
        gBoot.rmtfs = nullptr;
    }
    if (gBoot.edge) {
        IOFreeData(gBoot.edge, sizeof(AstonX70Edge));
        gBoot.edge = nullptr;
    }
    for (unsigned i = 0; i < AstonX70RmtfsFiles; ++i) {
        if (gBoot.nvBuf[i]) {
            IOFreeData(gBoot.nvBuf[i], gBoot.nvLen[i]);
            gBoot.nvBuf[i] = nullptr;
            gBoot.nvLen[i] = 0;
        }
    }
}

void readFatalReason(char *out, size_t cap) {
    if (!cap) return;
    out[0] = 0;
    if (!gBoot.smem.base || !gBoot.smem.size) return;
    uint32_t off = 0, sz = 0;
    int found = -1;
    if (gBoot.edge && gBoot.edge->part.size) {
        found = qcom_smem_find(&gBoot.smem, &gBoot.edge->part, kSmemSsrReasonMss0, &off, &sz);
    }
    if (found != QcomSmemOk) {
        QcomSmemPartition global = {};
        if (!qcom_smem_partition(&gBoot.smem, QCOM_SMEM_HOST_GLOBAL, QCOM_SMEM_HOST_GLOBAL, &global)) {
            found = qcom_smem_find(&gBoot.smem, &global, kSmemSsrReasonMss0, &off, &sz);
        }
    }
    if (found != QcomSmemOk || !sz || (off & 3) || off >= gBoot.smem.size || sz > gBoot.smem.size - off) return;
    size_t maxBytes = sz < cap - 1 ? sz : cap - 1;
    size_t used = 0;
    for (size_t i = 0; i < maxBytes; i += 4) {
        uint32_t w = qcom_smem_read32(&gBoot.smem, off + static_cast<uint32_t>(i));
        for (unsigned b = 0; b < 4 && used < maxBytes; ++b) {
            uint8_t ch = static_cast<uint8_t>((w >> (8 * b)) & 0xffu);
            if (!ch) { out[used] = 0; return; }
            out[used++] = (ch >= 32 && ch < 127) ? static_cast<char>(ch) : '?';
        }
    }
    out[used] = 0;
}

void publishDiag(bool readFatal) {
    AstonX70Rmtfs *fs = gBoot.rmtfs;
    char fatal[64] = {};
    if (readFatal) readFatalReason(fatal, sizeof fatal);
    char buf[128] = {};
    snprintf(buf, sizeof buf, "ref=%x path=%s fatal=%s",
             fs ? fs->last_refused : 0u,
             (fs && fs->refused_path[0]) ? fs->refused_path : "-",
             fatal[0] ? fatal : "-");
    bool same = true;
    for (size_t i = 0; i < sizeof buf; ++i) {
        if (buf[i] != gBoot.lastDiag[i]) { same = false; break; }
        if (!buf[i]) break;
    }
    if (same) return;
    for (size_t i = 0; i < sizeof buf; ++i) {
        gBoot.lastDiag[i] = buf[i];
        if (!buf[i]) break;
    }
    aston_x70_publish_diag(buf);
}

void snapshotRuntime() {
    AstonX70Edge *e = gBoot.edge;
    AstonX70Rmtfs *fs = gBoot.rmtfs;
    if (!e || !fs) return;
    const AstonX70Status &st = e->link.control.status;
    if (e->link.up) gBoot.lastLinkFlags |= 1u;
    if (e->link.control.router.hello_received) gBoot.lastLinkFlags |= 2u;
    if (gBoot.handoverReleased) gBoot.lastLinkFlags |= 4u;
    if (e->link.control.router.remote_count > gBoot.maxRemote)
        gBoot.maxRemote = e->link.control.router.remote_count;
    gBoot.words[7] = static_cast<int32_t>(e->slave);
    gBoot.words[9] = static_cast<int32_t>(gBoot.lastLinkFlags);
    gBoot.words[10] = static_cast<int32_t>(gBoot.maxRemote);
    gBoot.words[11] = static_cast<int32_t>(fs->received);
    gBoot.words[12] = static_cast<int32_t>(fs->refused);
    gBoot.words[13] = static_cast<int32_t>(fs->read_sectors);
    gBoot.words[14] = static_cast<int32_t>(fs->written_sectors);
    gBoot.words[15] = static_cast<int32_t>(fs->sync_ok);
    gBoot.words[16] = static_cast<int32_t>(st.valid);
    gBoot.words[17] = static_cast<int32_t>(st.card_count | (st.card_state[0] << 8) | (st.card_state[1] << 16));
    gBoot.words[18] = static_cast<int32_t>(st.mode);
    gBoot.words[19] = static_cast<int32_t>(st.registration | (st.packet_attach << 8));
    gBoot.words[20] = static_cast<int32_t>(st.packet_status);
    gBoot.words[21] = static_cast<int32_t>((st.format.ul_protocol & 0xffu) | ((st.format.dl_protocol & 0xffu) << 8));
    gBoot.words[22] = static_cast<int32_t>(e->tx_bytes);
    flushWords();
    if (fs->refused > 0) publishDiag(false);
}

void bootThread(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "aston-x70");
    setStage(StInit);
    if (!aston_x70_ready_for_boot()) {
        failStage(StInit, EBUSY);
        return;
    }

    int rc = loadNvReadOnly();
    if (rc) {
        failStage(StNvLoaded, rc);
        cleanupBeforeStart();
        return;
    }
    setStage(StNvLoaded);

    if (!mapWc(gBoot.meta, kMetaPa, kMetaSize) ||
        !mapWc(gBoot.scm, kScmPa, kScmSize) ||
        !mapWc(gBoot.rmtfsWin, kRmtfsPa, kRmtfsSize)) {
        failStage(StLowMapped, ENOMEM);
        cleanupBeforeStart();
        return;
    }
    bzero(gBoot.meta.va, kMetaSize);
    bzero(gBoot.scm.va, kScmSize);
    bzero(gBoot.rmtfsWin.va, kRmtfsSize);
    cleanToPoc(gBoot.rmtfsWin.va, kRmtfsSize);
    setStage(StLowMapped);

    AstonX70ScmCall assign = {};
    if (aston_x70_scm_assign_dsm(gBoot.scm.va, kScmSize, kScmPa, &assign)) {
        failStage(StDsmAssigned, EINVAL);
        cleanupBeforeStart();
        return;
    }
    cleanToPoc(gBoot.scm.va, ASTON_X70_SCM_BLOCK_BYTES);
    if (!scmOk(smcCall(assign.function, assign.arginfo, assign.x2, assign.x3, assign.x4, assign.x5))) {
        failStage(StDsmAssigned, EIO);
        cleanupBeforeStart();
        return;
    }
    gBoot.words[6] |= 1;
    setStage(StDsmAssigned);

    if (aston_x70_scm_assign_rmtfs(gBoot.scm.va, kScmSize, kScmPa, kRmtfsPa, &assign)) {
        failStage(StRmtfsAssigned, EINVAL);
        cleanupBeforeStart();
        return;
    }
    cleanToPoc(gBoot.scm.va, ASTON_X70_SCM_BLOCK_BYTES);
    if (!scmOk(smcCall(assign.function, assign.arginfo, assign.x2, assign.x3, assign.x4, assign.x5))) {
        failStage(StRmtfsAssigned, EIO);
        cleanupBeforeStart();
        return;
    }
    gBoot.words[6] |= 2;
    setStage(StRmtfsAssigned);

    gBoot.edge = static_cast<AstonX70Edge *>(IOMallocData(sizeof(AstonX70Edge)));
    gBoot.rmtfs = static_cast<AstonX70Rmtfs *>(IOMallocData(sizeof(AstonX70Rmtfs)));
    gBoot.rxStorage = static_cast<uint8_t *>(IOMallocData(AstonX70IntentBytes * AstonX70Intents));
    auto *scratch = static_cast<QcomMdtImage *>(IOMallocData(sizeof(QcomMdtImage)));
    if (!gBoot.edge || !gBoot.rmtfs || !gBoot.rxStorage || !scratch) {
        if (scratch) IOFreeData(scratch, sizeof(QcomMdtImage));
        failStage(StEdgePrepared, ENOMEM);
        cleanupBeforeStart();
        return;
    }
    bzero(gBoot.edge, sizeof(AstonX70Edge));
    bzero(gBoot.rmtfs, sizeof(AstonX70Rmtfs));

    sheng_adsp_ipcc_attach_mpss(wakeFromIrq);
    rc = sheng_adsp_smem_lock();
    if (!rc) {
        rc = aston_x70_edge_prepare(gBoot.edge, &gBoot.smem, gBoot.rxStorage,
                                    AstonX70IntentBytes * AstonX70Intents, ringCb, nullptr);
        sheng_adsp_smem_unlock();
    }
    if (rc) {
        IOFreeData(scratch, sizeof(QcomMdtImage));
        failStage(StEdgePrepared, rc);
        cleanupBeforeStart();
        return;
    }

    AstonX70RmtfsRam ram = {};
    for (unsigned i = 0; i < AstonX70RmtfsFiles; ++i) {
        ram.files[i] = {gBoot.nvBuf[i], gBoot.nvLen[i]};
    }
    ram.window = {gBoot.rmtfsWin.va, static_cast<uint32_t>(kRmtfsSize)};
    ram.bus_address = static_cast<uint32_t>(kRmtfsPa);
    rc = aston_x70_serve_ram(&gBoot.edge->link, gBoot.rmtfs, &ram);
    if (rc) {
        IOFreeData(scratch, sizeof(QcomMdtImage));
        failStage(StEdgePrepared, rc);
        cleanupBeforeStart();
        return;
    }
    gBoot.words[22] = static_cast<int32_t>(gBoot.edge->tx_bytes);
    setStage(StEdgePrepared);

    rc = sheng_adsp_modem_power(&gBoot.plan, 1);
    if (rc) {
        IOFreeData(scratch, sizeof(QcomMdtImage));
        failStage(StPowered, rc);
        cleanupBeforeStart();
        return;
    }
    gBoot.powerHeld = true;
    setStage(StPowered);

    AstonX70Layout dtbLayout = {};
    rc = stageImage(AstonX70Dtb, scratch, &dtbLayout);
    if (rc || !scmOk(smcCall(qcom_scm_fn(QCOM_SCM_SVC_PIL, QCOM_SCM_PAS_INIT_IMAGE),
                             qcom_scm_args(2, QCOM_SCM_VAL, QCOM_SCM_RW, 0),
                             aston_x70_regions[AstonX70Dtb].pas, kMetaPa, 0, 0)) ||
        !scmOk(smcCall(qcom_scm_fn(QCOM_SCM_SVC_PIL, QCOM_SCM_PAS_AUTH_AND_RESET),
                       qcom_scm_args(1, 0, 0, 0),
                       aston_x70_regions[AstonX70Dtb].pas, 0, 0, 0))) {
        IOFreeData(scratch, sizeof(QcomMdtImage));
        failStage(StDtbBooted, rc ? rc : EIO);
        cleanupBeforeStart();
        return;
    }
    setStage(StDtbBooted);

    AstonX70Layout mpssLayout = {};
    rc = stageImage(AstonX70Mpss, scratch, &mpssLayout);
    IOFreeData(scratch, sizeof(QcomMdtImage));
    if (rc || !scmOk(smcCall(qcom_scm_fn(QCOM_SCM_SVC_PIL, QCOM_SCM_PAS_INIT_IMAGE),
                             qcom_scm_args(2, QCOM_SCM_VAL, QCOM_SCM_RW, 0),
                             aston_x70_regions[AstonX70Mpss].pas, kMetaPa, 0, 0)) ||
        !scmOk(smcCall(qcom_scm_fn(QCOM_SCM_SVC_PIL, QCOM_SCM_PAS_MEM_SETUP),
                       qcom_scm_args(3, 0, 0, 0),
                       aston_x70_regions[AstonX70Mpss].pas,
                       aston_x70_regions[AstonX70Mpss].base, mpssLayout.span, 0))) {
        smcCall(qcom_scm_fn(QCOM_SCM_SVC_PIL, QCOM_SCM_PAS_SHUTDOWN),
                qcom_scm_args(1, 0, 0, 0), aston_x70_regions[AstonX70Dtb].pas, 0, 0, 0);
        failStage(StMpssLoaded, rc ? rc : EIO);
        cleanupBeforeStart();
        return;
    }
    setStage(StMpssLoaded);

    gBoot.mpssAuthAttempted = true;
    const uint64_t bootBegan = nowMs();
    if (!scmOk(smcCall(qcom_scm_fn(QCOM_SCM_SVC_PIL, QCOM_SCM_PAS_AUTH_AND_RESET),
                       qcom_scm_args(1, 0, 0, 0),
                       aston_x70_regions[AstonX70Mpss].pas, 0, 0, 0))) {
        failStage(StMpssStarted, EIO);
        // Never free DSM/RMTFS backing after attempting MPSS start.
        return;
    }
    setStage(StMpssStarted);

    rc = aston_x70_edge_start(gBoot.edge, nowMs());
    if (rc) {
        failStage(StMpssStarted, rc);
        return;
    }

    uint64_t liveAt = 0;
    unsigned extraQuery = AstonX70BasicCount;
    bool basicStarted = false, extraDone = false, readyRecorded = false;
    for (;;) {
        const uint64_t t = nowMs();
        rc = aston_x70_edge_pump(gBoot.edge, t);
        if (gBoot.edge->ready_seen && !readyRecorded) {
            readyRecorded = true;
            gBoot.words[8] = static_cast<int32_t>(t - bootBegan);
            setStage(StReady);
        }
        if (gBoot.edge->handover_seen && !gBoot.handoverReleased) {
            sheng_adsp_modem_power(&gBoot.plan, 0);
            gBoot.powerHeld = false;
            gBoot.handoverReleased = true;
        }
        if (rc < 0) {
            gBoot.words[23] = rc;
            snapshotRuntime();
            publishDiag(true);
            failStage(gBoot.everLive ? StLive : StReady, rc);
            return;
        }
        if (gBoot.edge->phase == AstonX70EdgeLive) {
            if (!liveAt) {
                liveAt = t;
                gBoot.everLive = true;
                setStage(StLive);
            }
            const bool haveCore = aston_x70_endpoint(&gBoot.edge->link.control, AstonX70Uim) ||
                                  aston_x70_endpoint(&gBoot.edge->link.control, AstonX70Dms);
            if (!basicStarted && haveCore && (t - liveAt) >= 1500) {
                const int src = aston_x70_sample(&gBoot.edge->link, t);
                gBoot.words[23] = src;
                if (src == AstonX70Waiting) basicStarted = true;
            } else if (basicStarted && !gBoot.edge->link.scan.active && !extraDone) {
                if (!gBoot.edge->link.control.pending && extraQuery < AstonX70QueryCount) {
                    const int qrc = aston_x70_query(&gBoot.edge->link.control, extraQuery, t);
                    if (qrc == AstonX70NoEndpoint || qrc == AstonX70Waiting) {
                        ++extraQuery;
                    } else if (qrc < 0) {
                        gBoot.words[23] = qrc;
                        ++extraQuery;
                    }
                } else if (!gBoot.edge->link.control.pending && extraQuery >= AstonX70QueryCount) {
                    extraDone = true;
                    gBoot.words[23] = gBoot.edge->link.scan.result;
                    publishDiag(false);
                    setStage(StSampled);
                }
            }
        }
        snapshotRuntime();
        (void)waitEvents(gBoot.edge->phase == AstonX70EdgeLive ? 500u : 100u);
    }
}
}  // namespace

extern "C" void aston_x70_boot_start(const QcomSmem *smem, const AstonX70Power *plan) {
    if (!smem || !plan || __atomic_exchange_n(&gBoot.started, true, __ATOMIC_ACQ_REL)) return;
    gBoot.smem = *smem;
    gBoot.plan = *plan;
    thread_t thread = nullptr;
    if (kernel_thread_start(bootThread, nullptr, &thread) != KERN_SUCCESS) {
        failStage(StInit, ENOMEM);
        return;
    }
    thread_deallocate(thread);
}
