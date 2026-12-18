// SPDX-License-Identifier: BSD-2-Clause-Patent
// PJE110 camera routing. Only one sensor may own CSID-Lite0 and VFE-Lite0 at a time.
// Round 4 verified Titan GDSC, MCLK2, IMX890 chip ID (0x0890), and CCI0 HW version (0x10070000).
// Stage 2 adds Lucid OLE CAM_CC_PLL0, hardware CCI0 Master 0 Queue 0, apps_smmu bypass (0x800/0x820),
// VFE-LITE0 + CSID-LITE0 + TPG13 self-test, CSIPHY2 3-phase C-PHY 2.1.2 for IMX890, and double-buffered
// DMA capture served via AstonCamera IOUserClient.
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSSharedPtr.h>
#include <mach/kmod.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <string.h>
#include "AppsSmmuLock.h"
#include "QcomRpmh.h"
#include "AstonCameraAbi.h"
extern "C" {
#include "SmmuBypass.h"
}

extern kmod_info_t g_kernel_kmod_info;
extern "C" void aston_camera_service_static_init(void) __asm__("__GLOBAL__sub_I_AstonCameraService.cpp");
extern "C" void aston_camera_service_start(void);
extern "C" bool sm8550_gcc_update32(volatile uint32_t *, uint32_t, uint32_t) __attribute__((weak_import));
extern "C" { volatile int32_t aston_camera_probe_stats[24]; }

namespace {
constexpr uint64_t kTlmm = 0x0f100000, kCamCc = 0x0ade0000, kCci0 = 0x0ac15000, kGccCameraPage = 0x00126000;
constexpr uint64_t kCommandDb = 0x81c60000, kRsc = 0x17a20000, kAppsSmmu = 0x15000000;
constexpr uint64_t kCsidLite0 = 0x0acca000, kVfeLite0 = 0x0accb000, kCsiphy2 = 0x0ace8000, kTpg13 = 0x0acf6000;
constexpr uint32_t kCommandDbSize = 0x20000, kTcsBase = 0xd00, kTcs = 2, kSmmuSize = 0xd0000;
constexpr uint16_t kSmmuSidIfe0 = 0x800, kSmmuSidIfe1 = 0x820;

// GCC camera page (0x00126000)
constexpr uint32_t kGccAhb = 0x004, kGccHfAxi = 0x010, kGccSfAxi = 0x01c, kGccXo = 0x028;

// CAMCC (0x0ade0000)
constexpr uint32_t kPll0Base = 0x0000;
constexpr uint32_t kPllMode = 0x00, kPllOpmode = 0x04, kPllLVal = 0x10, kPllAlpha = 0x14;
constexpr uint32_t kPllUserCtl = 0x18, kPllUserCtlU = 0x1c;
constexpr uint32_t kPllCfgCtl = 0x20, kPllCfgCtlU = 0x24, kPllCfgCtlU1 = 0x28;
constexpr uint32_t kPllTestCtl = 0x2c, kPllTestCtlU = 0x30, kPllTestCtlU1 = 0x34, kPllTestCtlU2 = 0x38;

constexpr uint32_t kCamFastAhbRcg = 0x10018, kCamSlowAhbRcg = 0x10148, kCamCphyRxRcg = 0x11290;
constexpr uint32_t kCamIfeLiteRcg = 0x13000, kCamIfeLiteBranch = 0x1312c, kCamCpasIfeLiteBranch = 0x13138;
constexpr uint32_t kCamIfeLiteCsidRcg = 0x1313c, kCamIfeLiteCsidBranch = 0x13268;
constexpr uint32_t kCamIfeLiteCphyRxBranch = 0x13274, kCamIfeLiteAhbBranch = 0x13278;
constexpr uint32_t kCamCci0Rcg = 0x13900, kCamCci0Branch = 0x13a2c;
constexpr uint32_t kCamCpasAhbBranch = 0x13c90, kCamCpasFastAhbBranch = 0x13c9c;
constexpr uint32_t kCamnocAxiRcg = 0x13de0, kCamnocAxiBranch = 0x13f0c;
constexpr uint32_t kTitanGdsc = 0x14058, kCamCoreAhbBranch = 0x1406c;
constexpr uint32_t kCamGdscClk = 0x1419c, kCamSleepClk = 0x142cc;
constexpr uint32_t kMclk2Rcg = 0x15260, kMclk2Branch = 0x1538c;
constexpr uint32_t kCamCsidCsiphyRxBranch = 0x15ab4;
constexpr uint32_t kCamCsi2PhyTimerRcg = 0x15bec, kCamCsi2PhyTimerBranch = 0x15d18, kCamCsiphy2Branch = 0x15d1c;

constexpr uint32_t kClockOff = 1u << 31, kPowerOn = 1u << 31, kGpioOutput = 1u << 9;
constexpr uint32_t kGdscUp = 1u << 16, kGdscDown = 1u << 15;
constexpr uint32_t kVrmModeHpm = 7u;
constexpr uint32_t kBcmVoteOn = (1u << 30) | (1u << 29) | (1u << 14) | 1u;
constexpr uint32_t kBcmVoteOff = 1u << 30;
constexpr uint32_t kCameraAhbHwCg = 1u << 1;

constexpr uint8_t kImx890 = 0x1a;
constexpr uint16_t kChipIdRegister = 0x0016, kExpectedChipId = 0x0890;

// CCI0 (0x0ac15000) Master 0 Queue 0 registers
constexpr uint32_t kCciHwVersion = 0x000, kCciResetCmd = 0x004, kCciQueueStart = 0x008, kCciHaltReq = 0x034;
constexpr uint32_t kCciM0SclCtl = 0x100, kCciM0SdaCtl0 = 0x104, kCciM0SdaCtl1 = 0x108, kCciM0SdaCtl2 = 0x10c;
constexpr uint32_t kCciM0MiscCtl = 0x110, kCciM0ReadData = 0x118, kCciM0ReadBufLvl = 0x11c;
constexpr uint32_t kCciM0Q0ExecWords = 0x300, kCciM0Q0CurWords = 0x304, kCciM0Q0LoadData = 0x310;
constexpr uint32_t kCciIrqGlobalClear = 0xc00, kCciIrqMask0 = 0xc04, kCciIrqClear0 = 0xc08, kCciIrqStatus0 = 0xc0c;
constexpr uint32_t kCciResetAll = 0x3f7u, kCciHaltM0 = 0x1u, kCciIrqEnableMask = 0x7fff7ff7u;
constexpr uint32_t kCciIrqRdDone = 1u << 0, kCciIrqReport = 1u << 4, kCciIrqResetDone = 1u << 24, kCciIrqHaltAck = 1u << 25;
constexpr uint32_t kCciIrqError = 0x18000ee6u;

// CSID-LITE0 (0x0acca000)
constexpr uint32_t kCsidRstCfg = 0x00c, kCsidRstCmd = 0x010, kCsidIrqCmd = 0x014, kCsidRupAupCmd = 0x018;
constexpr uint32_t kCsidTopIrqStatus = 0x07c, kCsidTopIrqMask = 0x080, kCsidTopIrqClear = 0x084;
constexpr uint32_t kCsidBufDoneStatus = 0x08c, kCsidBufDoneMask = 0x090, kCsidBufDoneClear = 0x094;
constexpr uint32_t kCsidRxIrqStatus = 0x09c, kCsidRxIrqClear = 0x0a4;
constexpr uint32_t kCsidRdi0IrqStatus = 0x0ec, kCsidRdi0IrqClear = 0x0f4;
constexpr uint32_t kCsidRxCfg0 = 0x200, kCsidRxCfg1 = 0x204;
constexpr uint32_t kCsidRdi0Cfg0 = 0x500, kCsidRdi0Ctrl = 0x504, kCsidRdi0Cfg1 = 0x510;
constexpr uint32_t kCsidRdi0SubPat = 0x548, kCsidRdi0SubPer = 0x54c;

// VFE-LITE0 (0x0accb000), BUS_REG_BASE = 0x200, WM0 = 0
constexpr uint32_t kVfeBusCgcOverride = 0x208, kVfeBusTestCtrl = 0x2dc;
constexpr uint32_t kVfeWm0Cfg = 0x400, kVfeWm0Addr = 0x404, kVfeWm0FrameIncr = 0x408;
constexpr uint32_t kVfeWm0ImgCfg0 = 0x40c, kVfeWm0ImgCfg2 = 0x414, kVfeWm0Packer = 0x418;
constexpr uint32_t kVfeWm0IrqSubPer = 0x430, kVfeWm0IrqSubPat = 0x434;
constexpr uint32_t kVfeWm0DropPer = 0x438, kVfeWm0DropPat = 0x43c;
constexpr uint32_t kVfeWm0PrefetchCfg = 0x460, kVfeWm0PrefetchMax = 0x464;

// TPG13 (0x0acf6000)
constexpr uint32_t kTpgCtrl = 0x064, kTpgVc0Cfg0 = 0x068, kTpgVc0Lfsr = 0x06c;
constexpr uint32_t kTpgVc0Hbi = 0x070, kTpgVc0Vbi = 0x074, kTpgVc0Bars = 0x078;
constexpr uint32_t kTpgVc0Dt0Cfg0 = 0x07c, kTpgVc0Dt0Cfg1 = 0x080, kTpgVc0Dt0Cfg2 = 0x084, kTpgClear = 0x1f4;

// PJE110 live FDT: sensor slots 0, 3 and 1, respectively. The AON CCI
// pads on master 1 of CCI1 are separate from its master 0 TLMM pads.
struct SensorRoute {
    uint64_t cciBase, phyBase;
    uint32_t mclkRcg, mclkBranch, cciRcg, cciBranch, timerRcg, timerBranch, phyBranch;
    uint16_t chipReg, chipId;
    uint8_t resetPin, mclkPin, sda, scl, master, slave, phy;
};
constexpr SensorRoute kWide = {kCci0, kCsiphy2, kMclk2Rcg, kMclk2Branch,
    kCamCci0Rcg, kCamCci0Branch, kCamCsi2PhyTimerRcg, kCamCsi2PhyTimerBranch, kCamCsiphy2Branch,
    kChipIdRegister, kExpectedChipId, 117, 102, 110, 111, 0, kImx890, 2};
constexpr SensorRoute kFront = {0x0ac16000, 0x0ace6000, 0x154c0, 0x155ec,
    0x13a30, 0x13b5c, 0x15ab8, 0x15be4, 0x15be8,
    0x0000, 0x3109, 120, 104, 208, 209, 1, 0x10, 1};
constexpr SensorRoute kUltra = {kCci0, 0x0acea000, 0x15130, 0x1525c,
    kCamCci0Rcg, kCamCci0Branch, 0x15d20, 0x15e4c, 0x15e50,
    0x0016, 0x0355, 118, 101, 112, 113, 1, 0x1a, 3};

const SensorRoute &routeFor(uint32_t mode) {
    if (mode == ASTON_CAM_MODE_S5K3P9) return kFront;
    if (mode == ASTON_CAM_MODE_IMX355) return kUltra;
    return kWide;
}

struct Mmio {
    OSSharedPtr<IOMemoryMap> map;
    volatile uint32_t *base = nullptr;

    bool open(uint64_t address, uint32_t size) {
        if (base) return true;
        IODeviceMemory *memory = IODeviceMemory::withRange(address, size);
        if (!memory) return false;
        map = OSSharedPtr<IOMemoryMap>(memory->map(kIOMapAnywhere | kIOMapInhibitCache), OSNoRetain);
        memory->release();
        if (map) base = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
        return base != nullptr;
    }
    void close() {
        base = nullptr;
        map.reset();
    }
    uint32_t read(uint32_t offset) const { return base[offset / 4]; }
    void write(uint32_t offset, uint32_t value) const {
        base[offset / 4] = value;
        __asm__ volatile("dsb sy" ::: "memory");
    }
    bool wait(uint32_t offset, uint32_t mask, uint32_t expected, unsigned polls = 200, unsigned stepUs = 10) const {
        for (unsigned n = 0; n < polls; ++n) {
            if ((read(offset) & mask) == expected) return true;
            IODelay(stepUs);
        }
        return false;
    }
};

void cacheRange(void *p, size_t len, int op) {
    uint64_t ctr = 0;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const size_t line = 4u << ((ctr >> 16) & 15);
    uintptr_t a = reinterpret_cast<uintptr_t>(p) & ~(line - 1);
    const uintptr_t end = reinterpret_cast<uintptr_t>(p) + len;
    for (; a < end; a += line) {
        if (op == 0) __asm__ volatile("dc cvac, %0" :: "r"(a) : "memory");
        else if (op == 1) __asm__ volatile("dc civac, %0" :: "r"(a) : "memory");
        else __asm__ volatile("dc ivac, %0" :: "r"(a) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

uint32_t smmuRd(void *ctx, unsigned off) { return static_cast<Mmio *>(ctx)->read(off); }
void smmuWr(void *ctx, unsigned off, uint32_t val) { static_cast<Mmio *>(ctx)->write(off, val); }

uint64_t nowNs() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns;
}

void sampleBufferStats(const uint8_t *buf, size_t bytes, uint32_t &nonzeroOut, uint32_t &hashOut) {
    uint32_t nz = 0;
    uint32_t h = 2166136261u;
    const size_t step = bytes > 8192 ? (bytes / 4096) : 1;
    for (size_t i = 0; i < bytes; i += step) {
        const uint8_t b = buf[i];
        if (b != 0) ++nz;
        h ^= b;
        h *= 16777619u;
    }
    nonzeroOut = nz;
    hashOut = h;
}

struct Pin {
    Mmio io;
    uint32_t savedConfig = 0, savedOutput = 0;
    bool changed = false;
    bool aonOwner = false;

    // Kalama TLMM advertises dual ownership in bit 11. PJE110 selects
    // qcom,apps on reset4 and the AON CCI pair. Preserve the initial owner
    // separately so power-down also releases the pins after a partial setup.
    uint32_t activeConfig() const {
        constexpr uint32_t present = 1u << 11, apps = 1u << 12;
        return (savedConfig & ~0x3ffu) | ((aonOwner && (savedConfig & present)) ? apps : 0);
    }

    void close() {
        restore();
        io.close();
    }
    bool open(unsigned number) {
        if (io.base) return true;
        if (!io.open(kTlmm + 0x1000 * number, 0x1000)) return false;
        aonOwner = number == kFront.resetPin || number == kFront.sda ||
                   number == kFront.scl || number == kFront.mclkPin;
        savedConfig = io.read(0);
        savedOutput = io.read(4) & 2;
        return true;
    }
    void output(bool high) {
        changed = true;
        io.write(4, high ? 2 : 0);
        io.write(0, activeConfig() | kGpioOutput);
    }
    void clockFunction() {
        changed = true;
        io.write(0, activeConfig() | (1u << 2) | (1u << 6));
    }
    void cciFunction(bool master1 = false) {
        changed = true;
        // Function 1, 4 mA on the wide sensor, 6 mA on master 1.
        io.write(0, activeConfig() | (1u << 2) | ((master1 ? 2u : 1u) << 6) | 3u);
    }
    void releaseLine(bool release) {
        changed = true;
        io.write(4, 0);
        io.write(0, activeConfig() | 3 | (release ? 0 : kGpioOutput));
    }
    void restore() {
        if (!changed || !io.base) return;
        io.write(4, savedOutput);
        io.write(0, savedConfig);
        changed = false;
    }
    bool high() const { return (io.read(4) & 1) != 0; }
    ~Pin() { restore(); }
};

struct SensorBus {
    Pin sda, scl;

    bool raiseClock() {
        scl.releaseLine(true);
        return scl.io.wait(4, 1, 1);
    }
    bool start() {
        sda.releaseLine(true);
        IODelay(5);
        if (!raiseClock() || !sda.high()) return false;
        IODelay(5);
        sda.releaseLine(false);
        IODelay(5);
        scl.releaseLine(false);
        return true;
    }
    bool bit(bool release, bool &sample) {
        sda.releaseLine(release);
        IODelay(5);
        if (!raiseClock()) return false;
        IODelay(5);
        sample = sda.high();
        scl.releaseLine(false);
        return true;
    }
    bool send(uint8_t value) {
        bool sample;
        for (unsigned mask = 0x80; mask; mask >>= 1)
            if (!bit((value & mask) != 0, sample)) return false;
        return bit(true, sample) && !sample;
    }
    bool receive(uint8_t &value, bool last) {
        value = 0;
        bool sample;
        for (unsigned i = 0; i < 8; ++i) {
            if (!bit(true, sample)) return false;
            value = static_cast<uint8_t>((value << 1) | sample);
        }
        return bit(last, sample);
    }
    bool readId(uint16_t &id) {
        uint8_t high = 0, low = 0;
        const bool ok = start() && send(kImx890 << 1) && send(kChipIdRegister >> 8)
            && send(kChipIdRegister & 0xff) && start() && send((kImx890 << 1) | 1)
            && receive(high, false) && receive(low, true);
        scl.releaseLine(false);
        sda.releaseLine(false);
        IODelay(5);
        raiseClock();
        IODelay(5);
        sda.releaseLine(true);
        if (ok) id = static_cast<uint16_t>((high << 8) | low);
        return ok;
    }
};

struct RegWrite8 {
    uint16_t reg;
    uint8_t val;
    uint8_t delayUs;
};

// CSIPHY v2.1.2 3-phase C-PHY base table (SM8550)
constexpr RegWrite8 kCsiphy3phV212[] = {
    {0x02f4, 0x00, 0}, {0x02f8, 0x00, 0}, {0x02fc, 0x00, 0}, {0x02f0, 0xef, 3},
    {0x06f4, 0x00, 0}, {0x06f8, 0x00, 0}, {0x06fc, 0x00, 0}, {0x06f0, 0xef, 3},
    {0x0af4, 0x00, 0}, {0x0af8, 0x00, 0}, {0x0afc, 0x00, 0}, {0x0af0, 0xef, 3},
    {0x0204, 0x00, 0}, {0x02e4, 0x00, 0}, {0x02e8, 0x7f, 0}, {0x02ec, 0x7f, 0},
    {0x0218, 0x3e, 0}, {0x021c, 0x41, 0}, {0x0220, 0x41, 0}, {0x0224, 0x7f, 0},
    {0x0228, 0x00, 0}, {0x022c, 0x00, 0}, {0x0264, 0x01, 0}, {0x0244, 0xb2, 0},
    {0x0310, 0x35, 0}, {0x02bc, 0xd0, 0}, {0x0254, 0x00, 0}, {0x0240, 0x00, 0},
    {0x0260, 0xa8, 0}, {0x0284, 0x00, 0}, {0x0290, 0x02, 0},
    {0x0604, 0x00, 0}, {0x06e4, 0x00, 0}, {0x06e8, 0x7f, 0}, {0x06ec, 0x7f, 0},
    {0x0618, 0x3e, 0}, {0x061c, 0x41, 0}, {0x0620, 0x41, 0}, {0x0624, 0x7f, 0},
    {0x0628, 0x00, 0}, {0x062c, 0x00, 0}, {0x0664, 0x01, 0}, {0x0644, 0xb2, 0},
    {0x0710, 0x35, 0}, {0x06bc, 0xd0, 0}, {0x0654, 0x00, 0}, {0x0640, 0x00, 0},
    {0x0660, 0xa8, 0}, {0x0684, 0x00, 0}, {0x0690, 0x02, 0},
    {0x0a04, 0x00, 0}, {0x0ae4, 0x00, 0}, {0x0ae8, 0x7f, 0}, {0x0aec, 0x7f, 0},
    {0x0a18, 0x3e, 0}, {0x0a1c, 0x41, 0}, {0x0a20, 0x41, 0}, {0x0a24, 0x7f, 0},
    {0x0a28, 0x00, 0}, {0x0a2c, 0x00, 0}, {0x0a64, 0x01, 0}, {0x0a44, 0xb2, 0},
    {0x0b10, 0x35, 0}, {0x0abc, 0xd0, 0}, {0x0a54, 0x00, 0}, {0x0a40, 0x00, 0},
    {0x0a60, 0xa8, 0}, {0x0a84, 0x00, 0}, {0x0a90, 0x02, 0},
};

// CSIPHY v2.1.2 1.5 Gsps C-PHY settings (covers IMX890 3.236 Gbps / 1.42 Gsps)
constexpr RegWrite8 kCsiphy212Datarate1p5Gsps[] = {
    {0x0268, 0xf1, 0}, {0x0294, 0x01, 0}, {0x0288, 0x20, 0}, {0x0278, 0x45, 0},
    {0x026c, 0x3d, 0}, {0x028c, 0x30, 0}, {0x0270, 0x00, 0}, {0x0274, 0x03, 0},
    {0x0668, 0xf1, 0}, {0x0694, 0x01, 0}, {0x0688, 0x20, 0}, {0x0678, 0x45, 0},
    {0x066c, 0x3d, 0}, {0x068c, 0x30, 0}, {0x0670, 0x00, 0}, {0x0674, 0x03, 0},
    {0x0a68, 0xf1, 0}, {0x0a94, 0x01, 0}, {0x0a88, 0x20, 0}, {0x0a78, 0x45, 0},
    {0x0a6c, 0x3d, 0}, {0x0a8c, 0x30, 0}, {0x0a70, 0x00, 0}, {0x0a74, 0x03, 10},
    {0x020c, 0x2e, 0}, {0x0208, 0x00, 0}, {0x0210, 0x00, 0}, {0x0214, 0x09, 0},
    {0x060c, 0x2e, 0}, {0x0608, 0x00, 0}, {0x0610, 0x00, 0}, {0x0614, 0x09, 0},
    {0x0a0c, 0x2e, 0}, {0x0a08, 0x00, 0}, {0x0a10, 0x00, 0}, {0x0a14, 0x09, 0},
};

struct Rail {
    const char *resource;
    uint32_t millivolts;
    uint32_t address = 0;
    bool enabled = false;
};

struct SensorPower {
    Rail vio{"ldob10", 1800}, vana{"ldom3", 2800}, custom1{"ldom5", 1800},
         digital{"ldom1", 1104}, custom2{"ldom7", 2800};
    Rail frontAnalog{"ldom4", 2800}, frontDigital{"ldog2", 1056};
    Rail ultraAnalog{"ldom6", 2850}, ultraDigital{"ldom2", 1200};
    uint32_t mode = ASTON_CAM_MODE_IMX890;
    Rail phy0p9{"ldoe1", 880}, phy1p2{"ldoe3", 1200};
    Mmio gcc, cam, rsc;
    Pin reset, mclk, vaf, cciSda, cciScl;
    QcomRscLayout layout{};
    uint32_t mmcxAddr = 0, mxcAddr = 0, mm0Addr = 0, mm1Addr = 0;
    uint32_t mmcxTurboIdx = 0, mxcNomIdx = 0;
    bool votedMm1 = false, railsResolved = false;
    bool titanOn = false, pll0Ok = false, cciReady = false, camssClksOn = false;
    bool sensorPowered = false;
    uint32_t oldGccAhb = 0, oldGccHfAxi = 0, oldGccSfAxi = 0, oldGccXo = 0;
    uint32_t oldGdsc = 0, oldRcg = 0, oldMclk = 0;
    uint32_t oldCamGdscClk = 0, oldCamSleepClk = 0;
    bool changedGccAhb = false, changedGccHfAxi = false, changedGccSfAxi = false, changedGccXo = false;
    bool changedGdsc = false, changedRcg = false, changedMclk = false;
    bool changedCamGdscClk = false, changedCamSleepClk = false;

    static void setRpmhFlag(uint32_t mask) {
        const uint32_t v = static_cast<uint32_t>(aston_camera_probe_stats[12]) | mask;
        aston_camera_probe_stats[12] = static_cast<int32_t>(v);
    }

    static void setTitanPhase(uint32_t phase) {
        const uint32_t v = (static_cast<uint32_t>(aston_camera_probe_stats[12]) & ~(0xfu << 16))
            | ((phase & 0xfu) << 16);
        aston_camera_probe_stats[12] = static_cast<int32_t>(v);
    }

    static uint32_t packClk16(uint32_t val) {
        return ((val & kClockOff) >> 16) | (val & 0x7fffu);
    }

    bool resolveRails() {
        if (railsResolved) return true;
        Mmio db;
        if (!db.open(kCommandDb, kCommandDbSize) || !rsc.open(kRsc, 0x10000)) return false;
        auto *buffer = static_cast<uint32_t *>(IOMallocData(kCommandDbSize));
        if (!buffer) return false;
        for (uint32_t offset = 0; offset < kCommandDbSize; offset += 4)
            buffer[offset / 4] = db.read(offset);
        Rail *rails[] = {&vio, &vana, &custom1, &digital, &custom2};
        bool valid = true;
        for (Rail *rail : rails) {
            QcomRpmhResource res{};
            if (qcom_cmd_db_find(reinterpret_cast<const uint8_t *>(buffer), kCommandDbSize, rail->resource, &res)) {
                valid = false;
                break;
            }
            rail->address = res.address;
        }
        Rail *phyRails[] = {&phy0p9, &phy1p2, &frontAnalog, &frontDigital, &ultraAnalog, &ultraDigital};
        for (Rail *rail : phyRails) {
            QcomRpmhResource res{};
            if (!qcom_cmd_db_find(reinterpret_cast<const uint8_t *>(buffer), kCommandDbSize, rail->resource, &res)) {
                rail->address = res.address;
            }
        }
        uint32_t rpmhMask = 0;
        QcomRpmhResource arc{};
        if (!qcom_cmd_db_find(reinterpret_cast<const uint8_t *>(buffer), kCommandDbSize, "mmcx.lvl", &arc)) {
            mmcxAddr = arc.address;
            rpmhMask |= 1u << 0;
            uint32_t idx = 0;
            if (!qcom_rpmh_level_index(&arc, 384u, &idx)) mmcxTurboIdx = idx;
            else if (arc.level_count) mmcxTurboIdx = arc.level_count - 1;
        }
        arc = {};
        if (!qcom_cmd_db_find(reinterpret_cast<const uint8_t *>(buffer), kCommandDbSize, "mxc.lvl", &arc)) {
            mxcAddr = arc.address;
            rpmhMask |= 1u << 1;
            uint32_t idx = 0;
            if (!qcom_rpmh_level_index(&arc, 256u, &idx)) mxcNomIdx = idx;
            else if (arc.level_count) mxcNomIdx = arc.level_count - 1;
        }
        QcomRpmhResource bcm{};
        if (!qcom_cmd_db_find(reinterpret_cast<const uint8_t *>(buffer), kCommandDbSize, "MM0", &bcm)) {
            mm0Addr = bcm.address;
            rpmhMask |= 1u << 2;
        }
        bcm = {};
        if (!qcom_cmd_db_find(reinterpret_cast<const uint8_t *>(buffer), kCommandDbSize, "MM1", &bcm)) {
            mm1Addr = bcm.address;
            rpmhMask |= 1u << 3;
        }
        rpmhMask |= ((mmcxTurboIdx & 0xfu) << 8) | ((mxcNomIdx & 0xfu) << 12);
        aston_camera_probe_stats[12] = static_cast<int32_t>(rpmhMask);
        IOFreeData(buffer, kCommandDbSize);
        layout = qcom_rsc_layout(rsc.read(0));
        railsResolved = valid;
        return valid;
    }

    bool sendRpmh(const uint32_t *addresses, const uint32_t *values, unsigned count) {
        if (!rsc.base || !count || count > 4) return false;
        AppsSmmuLock lock;
        if (!lock.ready()) return false;
        const uint32_t offset = kTcsBase + layout.tcs_stride * kTcs;
        if (!rsc.read(offset + layout.status) || rsc.read(offset + layout.control)
            || rsc.read(offset + layout.cmd_enable)) return false;
        QcomRpmhWrite writes[20];
        const unsigned n = qcom_rpmh_active_request(&layout, kTcs, addresses, values, count, writes, 20);
        if (!n) return false;
        for (unsigned i = 0; i < n; ++i) rsc.write(kTcsBase + writes[i].offset, writes[i].value);
        IODelay(100);
        const bool ok = rsc.wait(offset + layout.status, 1, 1);
        const unsigned finish = qcom_rpmh_finish(&layout, kTcs, writes, 20);
        for (unsigned i = 0; i < finish; ++i) rsc.write(kTcsBase + writes[i].offset, writes[i].value);
        return ok;
    }

    bool voteSingle(uint32_t addr, uint32_t val) {
        return addr && sendRpmh(&addr, &val, 1);
    }

    bool readRpmh(uint32_t addr, uint32_t &out) {
        out = 0;
        if (!rsc.base || !addr) return false;
        AppsSmmuLock lock;
        if (!lock.ready()) return false;
        const uint32_t offset = kTcsBase + layout.tcs_stride * kTcs;
        if (!rsc.read(offset + layout.status) || rsc.read(offset + layout.control)
            || rsc.read(offset + layout.cmd_enable)) return false;
        rsc.write(offset + layout.control, 0);
        rsc.write(kTcsBase + layout.irq_clear, 1u << kTcs);
        rsc.write(offset + layout.cmd_msgid, 8u | (1u << 8));
        rsc.write(offset + layout.cmd_addr, addr);
        rsc.write(offset + layout.wait_for_cmpl, 1u);
        rsc.write(offset + layout.cmd_enable, 1u);
        rsc.write(offset + layout.control, 1u << 16);
        rsc.write(offset + layout.control, (1u << 16) | (1u << 24));
        IODelay(100);
        const bool ok = rsc.wait(offset + layout.status, 1, 1);
        if (ok) out = rsc.read(offset + layout.cmd_data + 8);
        QcomRpmhWrite writes[4];
        const unsigned finish = qcom_rpmh_finish(&layout, kTcs, writes, 4);
        for (unsigned i = 0; i < finish; ++i) rsc.write(kTcsBase + writes[i].offset, writes[i].value);
        return ok;
    }

    bool vote(Rail &rail, bool enable) {
        if (!enable && !rail.enabled) return true;
        if (!rail.address) return false;
        if (enable) {
            rail.enabled = true;
            const uint32_t addresses[] = {rail.address, rail.address + 8, rail.address + 4};
            const uint32_t values[] = {rail.millivolts, kVrmModeHpm, 1u};
            return sendRpmh(addresses, values, 3);
        }
        const uint32_t offAddr = rail.address + 4;
        const uint32_t offVal = 0u;
        const bool ok = sendRpmh(&offAddr, &offVal, 1);
        if (ok) rail.enabled = false;
        return ok;
    }

    bool requestBranch(uint32_t offset, uint32_t saved, bool &changed) {
        if (saved & 1) return true;
        if (!sm8550_gcc_update32) return false;
        const bool written = sm8550_gcc_update32(gcc.base + offset / 4, 0, 1);
        changed = (gcc.read(offset) & 1) != 0;
        return written && changed;
    }

    bool setRcg(uint32_t rcgOffset, uint32_t mask, uint32_t value) {
        const uint32_t cur = cam.read(rcgOffset + 4);
        if ((cur & mask) == (value & mask) && !(cam.read(rcgOffset) & 1u)) return true;
        if (!cam.wait(rcgOffset, 1, 0, 500, 10)) return false;
        cam.write(rcgOffset + 4, (cur & ~mask) | (value & mask));
        cam.write(rcgOffset, cam.read(rcgOffset) | 1u);
        return cam.wait(rcgOffset, 1, 0, 500, 10);
    }

    bool enableBranch(uint32_t branchOffset, uint32_t waitMask = kClockOff) {
        const uint32_t cur = cam.read(branchOffset);
        if (!(cur & 1u)) {
            cam.write(branchOffset, cur | 1u);
        }
        return cam.wait(branchOffset, waitMask, 0, 500, 10);
    }

    void disableBranch(uint32_t branchOffset) {
        const uint32_t cur = cam.read(branchOffset);
        if (cur & 1u) {
            cam.write(branchOffset, cur & ~1u);
            (void)cam.wait(branchOffset, kClockOff, kClockOff, 200, 10);
        }
    }

    bool enablePll0() {
        if (!cam.base) return false;
        const uint32_t mode = cam.read(kPll0Base + kPllMode);
        const uint32_t op = cam.read(kPll0Base + kPllOpmode);
        if ((op & 1u) && (mode & 1u) && (mode & (1u << 31))) {
            // Ensure MAIN, EVEN, ODD outputs are enabled
            const uint32_t uctl = cam.read(kPll0Base + kPllUserCtl);
            if ((uctl & 0x7u) != 0x7u) cam.write(kPll0Base + kPllUserCtl, uctl | 0x7u);
            pll0Ok = true;
            return true;
        }
        // SM8550 cam_cc_pll0_config (1200 MHz MAIN, 600 MHz EVEN, 400 MHz ODD)
        cam.write(kPll0Base + kPllLVal, 0x3eu | (0x44u << 16) | (0x44u << 24));
        cam.write(kPll0Base + kPllAlpha, 0x8000u);
        cam.write(kPll0Base + kPllCfgCtl, 0x20485699u);
        cam.write(kPll0Base + kPllCfgCtlU, 0x00182261u);
        cam.write(kPll0Base + kPllCfgCtlU1, 0x82aa299cu);
        cam.write(kPll0Base + kPllUserCtl, 0x00008400u);
        cam.write(kPll0Base + kPllUserCtlU, 0x00000005u);
        cam.write(kPll0Base + kPllTestCtl, 0x00000000u);
        cam.write(kPll0Base + kPllTestCtlU, 0x00000003u);
        cam.write(kPll0Base + kPllTestCtlU1, 0x00009000u);
        cam.write(kPll0Base + kPllTestCtlU2, 0x00000034u);

        cam.write(kPll0Base + kPllMode, mode & ~1u);
        cam.write(kPll0Base + kPllOpmode, 0u);  // STANDBY
        cam.write(kPll0Base + kPllMode, (mode & ~1u) | (1u << 2));  // PLL_RESET_N
        IODelay(10);
        cam.write(kPll0Base + kPllOpmode, 1u);  // RUN
        if (!cam.wait(kPll0Base + kPllMode, 1u << 31, 1u << 31, 500, 10)) {
            pll0Ok = false;
            return false;
        }
        cam.write(kPll0Base + kPllUserCtl, cam.read(kPll0Base + kPllUserCtl) | 0x7u);
        cam.write(kPll0Base + kPllMode, cam.read(kPll0Base + kPllMode) | 1u);
        IODelay(10);
        pll0Ok = true;
        return true;
    }

    int enableTitanAndClocks(bool withSensorMclk) {
        if (!gcc.open(kGccCameraPage, 0x1000) || !cam.open(kCamCc, 0x20000)) return -71;
        oldGccAhb = gcc.read(kGccAhb);
        oldGccHfAxi = gcc.read(kGccHfAxi);
        oldGccSfAxi = gcc.read(kGccSfAxi);
        oldGccXo = gcc.read(kGccXo);
        aston_camera_probe_stats[5] = static_cast<int32_t>(oldGccAhb);
        aston_camera_probe_stats[6] = static_cast<int32_t>(oldGccXo);
        const bool xoRequested = requestBranch(kGccXo, oldGccXo, changedGccXo);
        const bool ahbRequested = requestBranch(kGccAhb, oldGccAhb, changedGccAhb);
        const bool hfAxiRequested = requestBranch(kGccHfAxi, oldGccHfAxi, changedGccHfAxi);
        const bool sfAxiRequested = requestBranch(kGccSfAxi, oldGccSfAxi, changedGccSfAxi);
        const bool xoActive = xoRequested && gcc.wait(kGccXo, kClockOff, 0);
        const bool ahbActive = ahbRequested
            && ((gcc.read(kGccAhb) & kCameraAhbHwCg) || gcc.wait(kGccAhb, kClockOff, 0));
        const uint32_t hfAxiAfter = gcc.read(kGccHfAxi);
        const uint32_t sfAxiAfter = gcc.read(kGccSfAxi);
        aston_camera_probe_stats[7] = static_cast<int32_t>(gcc.read(kGccAhb));
        aston_camera_probe_stats[8] = static_cast<int32_t>(gcc.read(kGccXo));
        aston_camera_probe_stats[15] = static_cast<int32_t>(packClk16(hfAxiAfter) | (packClk16(sfAxiAfter) << 16));
        if (hfAxiRequested && ((hfAxiAfter & kCameraAhbHwCg) || gcc.wait(kGccHfAxi, kClockOff, 0) || (hfAxiAfter & 1u))) {
            setRpmhFlag(1u << 20);
        }
        if (sfAxiRequested && ((sfAxiAfter & kCameraAhbHwCg) || gcc.wait(kGccSfAxi, kClockOff, 0) || (sfAxiAfter & 1u))) {
            setRpmhFlag(1u << 21);
        }
        if (!xoActive) return -72;
        if (!ahbActive) return -73;

        oldCamGdscClk = cam.read(kCamGdscClk);
        oldCamSleepClk = cam.read(kCamSleepClk);
        if (!(oldCamGdscClk & 1)) {
            changedCamGdscClk = true;
            cam.write(kCamGdscClk, oldCamGdscClk | 1);
        }
        if (!(oldCamSleepClk & 1)) {
            changedCamSleepClk = true;
            cam.write(kCamSleepClk, oldCamSleepClk | 1);
        }
        if (!cam.wait(kCamGdscClk, kClockOff, 0) || !cam.wait(kCamSleepClk, kClockOff, 0)) return -79;

        uint32_t oldMm0 = 0xffffu, oldMm1 = 0xffffu;
        const bool mm0ReadOk = readRpmh(mm0Addr, oldMm0);
        if (!mm0ReadOk) oldMm0 = 0xffffu;
        if (!readRpmh(mm1Addr, oldMm1)) oldMm1 = 0xffffu;
        aston_camera_probe_stats[13] = static_cast<int32_t>((oldMm0 & 0xffffu) | ((oldMm1 & 0xffffu) << 16));
        if (mxcAddr && voteSingle(mxcAddr, mxcNomIdx)) setRpmhFlag(1u << 5);
        if (mm1Addr && voteSingle(mm1Addr, kBcmVoteOn)) {
            votedMm1 = true;
            setRpmhFlag(1u << 7);
        }
        if (mm0Addr && (!mm0ReadOk || (oldMm0 & 0x0fffffffu) == 0u) && voteSingle(mm0Addr, kBcmVoteOn)) {
            setRpmhFlag(1u << 6);
        }
        IODelay(200);

        oldGdsc = cam.read(kTitanGdsc);
        const uint32_t gdscConfig = cam.read(kTitanGdsc + 4);
        aston_camera_probe_stats[3] = static_cast<int32_t>(oldGdsc);
        aston_camera_probe_stats[9] = static_cast<int32_t>(gdscConfig);
        aston_camera_probe_stats[11] = static_cast<int32_t>(oldGdsc);
        if (oldGdsc == UINT32_MAX || gdscConfig == UINT32_MAX) return -74;
        if ((oldGdsc & kPowerOn) || (gdscConfig & kGdscUp)) {
            setTitanPhase(3);
            titanOn = true;
        } else {
            if (oldGdsc & 1) {
                changedGdsc = true;
                cam.write(kTitanGdsc, oldGdsc & ~1u);
                IODelay(1);
            }
            bool on = cam.wait(kTitanGdsc + 4, kGdscUp, kGdscUp)
                || (cam.read(kTitanGdsc) & kPowerOn);
            if (on) {
                setTitanPhase(1);
            } else {
                if (mmcxAddr && voteSingle(mmcxAddr, mmcxTurboIdx)) {
                    setRpmhFlag(1u << 4);
                    IODelay(200);
                }
                on = cam.wait(kTitanGdsc + 4, kGdscUp, kGdscUp)
                    || (cam.read(kTitanGdsc) & kPowerOn);
                if (on) setTitanPhase(2);
            }
            aston_camera_probe_stats[9] = static_cast<int32_t>(cam.read(kTitanGdsc + 4));
            aston_camera_probe_stats[11] = static_cast<int32_t>(cam.read(kTitanGdsc));
            if (!on) return -75;
            titanOn = true;
            IODelay(10);
        }

        if (withSensorMclk) {
            oldMclk = cam.read(routeFor(mode).mclkBranch);
            oldRcg = cam.read(routeFor(mode).mclkRcg + 4);
            constexpr uint32_t kRcgFields = 0x371f;
            if ((oldRcg & kRcgFields) != 1) {
                if ((oldMclk & 1) || !cam.wait(routeFor(mode).mclkRcg, 1, 0)) return -76;
                changedRcg = true;
                cam.write(routeFor(mode).mclkRcg + 4, (oldRcg & ~kRcgFields) | 1);
                cam.write(routeFor(mode).mclkRcg, cam.read(routeFor(mode).mclkRcg) | 1);
                if (!cam.wait(routeFor(mode).mclkRcg, 1, 0)) return -77;
            }
            mclk.clockFunction();
            if (!(oldMclk & 1)) {
                changedMclk = true;
                cam.write(routeFor(mode).mclkBranch, oldMclk | 1);
            }
            const bool clocked = cam.wait(routeFor(mode).mclkBranch, kClockOff, 0);
            aston_camera_probe_stats[10] = static_cast<int32_t>(cam.read(routeFor(mode).mclkBranch));
            if (!clocked) return -78;
        }
        return 0;
    }

    bool enableCamssClocks(bool enablePhy) {
        if (!cam.base) return false;
        if (!enablePll0()) return false;
        aston_camera_probe_stats[16] = 1;
        // Core & CPAS AHB/AXI clocks
        if (!setRcg(kCamSlowAhbRcg, 0x371fu, 0x20eu)) return false;  // 80 MHz
        if (!setRcg(kCamFastAhbRcg, 0x371fu, 0x203u)) return false;  // 300 MHz
        if (!setRcg(kCamnocAxiRcg, 0x071fu, 0x203u)) return false;   // 300 MHz
        if (!setRcg(routeFor(mode).cciRcg, 0x371fu, 0x21fu)) return false;     // 37.5 MHz
        if (!setRcg(kCamCphyRxRcg, 0x071fu, 0x105u)) return false;   // 400 MHz
        if (!setRcg(kCamIfeLiteRcg, 0x071fu, 0x105u)) return false;  // 400 MHz
        if (!setRcg(kCamIfeLiteCsidRcg, 0x071fu, 0x105u)) return false; // 400 MHz
        if (!setRcg(routeFor(mode).timerRcg, 0x071fu, 0x202u)) return false; // 400 MHz

        if (!enableBranch(kCamCoreAhbBranch, kClockOff)) {
            // core_ahb can be HW gated on some revisions; ensure bit 0 set
            IODelay(20);
        }
        const bool cpasOk = enableBranch(kCamCpasAhbBranch);
        const bool fastAhbOk = enableBranch(kCamCpasFastAhbBranch);
        const bool camnocOk = enableBranch(kCamnocAxiBranch);
        const bool cciOk = enableBranch(routeFor(mode).cciBranch);
        const bool cpasIfeOk = enableBranch(kCamCpasIfeLiteBranch);
        const bool ifeLiteOk = enableBranch(kCamIfeLiteBranch);
        const bool ifeAhbOk = enableBranch(kCamIfeLiteAhbBranch);
        const bool ifeCphyOk = enableBranch(kCamIfeLiteCphyRxBranch);
        const bool ifeCsidOk = enableBranch(kCamIfeLiteCsidBranch);
        const bool csidRxOk = enableBranch(kCamCsidCsiphyRxBranch);
        if (cpasOk) setRpmhFlag(1u << 24);
        if (camnocOk) setRpmhFlag(1u << 25);
        if (cciOk) setRpmhFlag(1u << 26);

        if (enablePhy) {
            if (phy0p9.address) (void)vote(phy0p9, true);
            if (phy1p2.address) (void)vote(phy1p2, true);
            IODelay(100);
            (void)enableBranch(routeFor(mode).timerBranch);
            (void)enableBranch(routeFor(mode).phyBranch);
        }

        camssClksOn = cpasOk && fastAhbOk && camnocOk && cciOk && cpasIfeOk
            && ifeLiteOk && ifeAhbOk && ifeCphyOk && ifeCsidOk && csidRxOk;
        return camssClksOn;
    }

    void disableCamssClocks() {
        if (!cam.base) return;
        disableBranch(routeFor(mode).phyBranch);
        disableBranch(routeFor(mode).timerBranch);
        disableBranch(routeFor(mode).cciBranch);
        disableBranch(kCamCsidCsiphyRxBranch);
        disableBranch(kCamIfeLiteCsidBranch);
        disableBranch(kCamIfeLiteCphyRxBranch);
        disableBranch(kCamIfeLiteAhbBranch);
        disableBranch(kCamIfeLiteBranch);
        disableBranch(kCamCpasIfeLiteBranch);
        disableBranch(kCamnocAxiBranch);
        disableBranch(kCamCpasFastAhbBranch);
        disableBranch(kCamCpasAhbBranch);
        disableBranch(kCamCoreAhbBranch);
        // Never turn off shared phy0p9 (ldoe1) / phy1p2 (ldoe3)
        camssClksOn = false;
    }

    int powerSensorOn(bool withSensor, uint32_t selected = ASTON_CAM_MODE_IMX890) {
        mode = selected;
        const auto &route = routeFor(mode);
        if (!resolveRails()) return -2;
        if (withSensor) {
            if (!reset.open(route.resetPin) || !mclk.open(route.mclkPin)) return -2;
            if (mode == ASTON_CAM_MODE_IMX890 && !vaf.open(52)) return -2;
            reset.output(false);
            sensorPowered = true; // Also unwind a partial sequence on error.
            if (mode == ASTON_CAM_MODE_S5K3P9) {
                if (!vote(frontAnalog, true)) return -41;
                if (!vote(frontDigital, true)) return -42;
                if (!vote(vio, true)) return -43;
                IOSleep(1);
                reset.output(true);
                IOSleep(1);
            } else if (mode == ASTON_CAM_MODE_IMX355) {
                if (!vote(ultraAnalog, true)) return -44;
                IOSleep(1);
                if (!vote(ultraDigital, true)) return -45;
                IOSleep(1);
                if (!vote(vio, true)) return -43;
                IOSleep(1);
            } else {
                if (!vote(vio, true)) return -3;
                IOSleep(1);
                if (!vote(vana, true)) return -4;
                IOSleep(1);
                if (!vote(custom1, true) || !vote(digital, true)) return -5;
                vaf.output(true);
                IOSleep(1);
                if (!vote(custom2, true)) return -6;
                IOSleep(1);
            }
        }
        const int clockResult = enableTitanAndClocks(withSensor);
        if (clockResult) return clockResult;
        if (withSensor) {
            IOSleep(1);
            if (mode != ASTON_CAM_MODE_S5K3P9) reset.output(true);
            IOSleep(10);
        }
        return 0;
    }

    bool stop() {
        bool clean = true;
        cciSda.restore();
        cciScl.restore();
        cciReady = false;
        disableCamssClocks();
        if (reset.changed && mode != ASTON_CAM_MODE_S5K3P9) reset.output(false);
        if (changedMclk && cam.base) {
            cam.write(routeFor(mode).mclkBranch, oldMclk);
            clean = cam.wait(routeFor(mode).mclkBranch, kClockOff, kClockOff) && clean;
            changedMclk = false;
        }
        if (reset.changed && mode == ASTON_CAM_MODE_S5K3P9) {
            IOSleep(1);
            reset.output(false);
            IOSleep(1);
        }
        if (changedRcg && cam.base) {
            cam.write(routeFor(mode).mclkRcg + 4, oldRcg);
            cam.write(routeFor(mode).mclkRcg, cam.read(routeFor(mode).mclkRcg) | 1);
            clean = cam.wait(routeFor(mode).mclkRcg, 1, 0) && clean;
            changedRcg = false;
        }
        if (changedGdsc && cam.base) {
            cam.write(kTitanGdsc, oldGdsc);
            clean = (cam.wait(kTitanGdsc + 4, kGdscDown, kGdscDown)
                || !(cam.read(kTitanGdsc) & kPowerOn)) && clean;
            changedGdsc = false;
        }
        titanOn = false;
        if (changedCamSleepClk && cam.base) {
            cam.write(kCamSleepClk, oldCamSleepClk);
            clean = cam.wait(kCamSleepClk, kClockOff, kClockOff) && clean;
            changedCamSleepClk = false;
        }
        if (changedCamGdscClk && cam.base) {
            cam.write(kCamGdscClk, oldCamGdscClk);
            clean = cam.wait(kCamGdscClk, kClockOff, kClockOff) && clean;
            changedCamGdscClk = false;
        }
        if (changedGccSfAxi && gcc.base) {
            clean = sm8550_gcc_update32(gcc.base + kGccSfAxi / 4, 1, oldGccSfAxi & 1) && clean;
            changedGccSfAxi = false;
        }
        if (changedGccHfAxi && gcc.base) {
            clean = sm8550_gcc_update32(gcc.base + kGccHfAxi / 4, 1, oldGccHfAxi & 1) && clean;
            changedGccHfAxi = false;
        }
        if (changedGccXo && gcc.base) {
            clean = sm8550_gcc_update32(gcc.base + kGccXo / 4, 1, oldGccXo & 1) && clean;
            changedGccXo = false;
        }
        if (changedGccAhb && gcc.base) {
            clean = sm8550_gcc_update32(gcc.base + kGccAhb / 4, 1, oldGccAhb & 1) && clean;
            changedGccAhb = false;
        }
        if (votedMm1) {
            clean = voteSingle(mm1Addr, kBcmVoteOff) && clean;
            votedMm1 = false;
        }
        if (sensorPowered) {
            if (mode == ASTON_CAM_MODE_S5K3P9) {
                clean = vote(vio, false) && clean;
                clean = vote(frontDigital, false) && clean;
                clean = vote(frontAnalog, false) && clean;
            } else if (mode == ASTON_CAM_MODE_IMX355) {
                clean = vote(vio, false) && clean;
                IOSleep(1);
                clean = vote(ultraDigital, false) && clean;
                IOSleep(1);
                clean = vote(ultraAnalog, false) && clean;
            } else {
                clean = vote(custom2, false) && clean;
                if (vaf.changed) vaf.output(false);
                IOSleep(1);
                clean = vote(digital, false) && clean;
                clean = vote(vana, false) && clean;
                clean = vote(custom1, false) && clean;
                clean = vote(vio, false) && clean;
            }
            sensorPowered = false;
        }
        cciSda.close();
        cciScl.close();
        reset.close();
        mclk.close();
        vaf.close();
        return clean;
    }
};

struct HardwareCci {
    // OnePlus SM8550 cam_cci_dev.h: the opcode occupies the low nibble.
    enum Command : uint32_t {
        SetParam = 1, Lock = 6, Unlock = 7, Report = 8, Write = 9, Read = 10, WriteNoStop = 11
    };
    Mmio io;
    uint32_t lastIrq = 0;
    uint32_t mode = ASTON_CAM_MODE_IMX890;

    bool second() const { return routeFor(mode).master == 1; }
    uint32_t port(uint32_t offset) const { return offset + (second() ? 0x100 : 0); }
    uint32_t queue(uint32_t offset) const { return offset + (second() ? 0x200 : 0); }

    void ack(uint32_t status) {
        io.write(kCciIrqClear0, status);
        io.write(kCciIrqGlobalClear, 1u);
    }

    int waitStatus(uint32_t wanted, uint32_t *seen = nullptr) {
        uint32_t have = 0;
        for (unsigned n = 0; n < 2000; ++n) {
            const uint32_t st = io.read(kCciIrqStatus0);
            if (st) {
                ack(st);
                have |= st;
            }
            if (have & (second() ? 0x60ee6000u : kCciIrqError)) {
                if (seen) *seen = have;
                return -6;  // NACK / bus error
            }
            if ((have & wanted) == wanted) {
                if (seen) *seen = have;
                return 0;
            }
            IODelay(25);
        }
        if (seen) *seen = have;
        return -60;  // timeout
    }

    bool init(uint32_t &hwVersionOut) {
        if (!io.open(routeFor(mode).cciBase, 0x1000)) return false;
        hwVersionOut = io.read(kCciHwVersion);
        io.write(kCciIrqMask0, kCciIrqEnableMask);
        ack(0xffffffffu);
        io.write(kCciResetCmd, second() ? 0x3f001u : kCciResetAll);
        if (waitStatus(kCciIrqResetDone, &lastIrq) != 0) return false;
        // Fast mode (400 kHz) from PJE110 DTS at 37.5 MHz cci_0_clk_src
        io.write(port(kCciM0SclCtl), (0x26u << 16) | 0x38u);
        io.write(port(kCciM0SdaCtl0), (0x28u << 16) | 0x28u);
        io.write(port(kCciM0SdaCtl1), (0x16u << 16) | 0x23u);
        io.write(port(kCciM0SdaCtl2), 0x3eu);
        io.write(port(kCciM0MiscCtl), (6u << 4) | 3u);
        return true;
    }

    void recover() {
        io.write(kCciHaltReq, second() ? 2u : kCciHaltM0);
        (void)waitStatus(second() ? 1u << 26 : kCciIrqHaltAck);
        uint32_t ver = 0;
        (void)init(ver);
    }

    int run(uint32_t wanted) {
        io.write(queue(kCciM0Q0ExecWords), io.read(queue(kCciM0Q0CurWords)));
        io.write(kCciQueueStart, second() ? 4u : 1u);
        uint32_t seen = 0;
        const int rc = waitStatus(wanted, &seen);
        if (rc) recover();
        lastIrq = seen;
        return rc;
    }

    static uint32_t setParam(uint8_t addr7) {
        return SetParam | (static_cast<uint32_t>(addr7 & 0x7fu) << 4) | (3u << 16);
    }

    int read16(uint8_t addr7, uint16_t reg, uint16_t &valOut, bool byteAddress = false) {
        if (!io.base) return -5;
        if (byteAddress && reg > 0xffu) return -22;
        if (io.read(queue(kCciM0Q0CurWords)) != 0) return -16;
        io.write(queue(kCciM0Q0LoadData), setParam(addr7));
        io.write(queue(kCciM0Q0LoadData), Lock);
        const uint32_t address = byteAddress ? (1u << 4) | (static_cast<uint32_t>(reg) << 8)
            : (2u << 4) | (static_cast<uint32_t>(reg >> 8) << 8) | (static_cast<uint32_t>(reg & 0xffu) << 16);
        io.write(queue(kCciM0Q0LoadData), WriteNoStop | address);
        io.write(queue(kCciM0Q0LoadData), Read | (2u << 4));
        io.write(queue(kCciM0Q0LoadData), Unlock);
        const int rc = run(second() ? 1u << 12 : kCciIrqRdDone);
        if (rc) return rc;
        if ((io.read(port(kCciM0ReadBufLvl)) & 0xffu) != 1u) {
            const uint32_t seen = lastIrq;
            recover();
            lastIrq = seen;
            return -5;
        }
        const uint32_t word = io.read(port(kCciM0ReadData));
        valOut = static_cast<uint16_t>(((word >> 8) & 0xffu) << 8 | ((word >> 16) & 0xffu));
        return 0;
    }

    int identify(uint32_t &version, uint16_t &chip, uint32_t selected = ASTON_CAM_MODE_IMX890) {
        if (routeFor(mode).cciBase != routeFor(selected).cciBase) io.close();
        mode = selected;
        const auto &route = routeFor(mode);
        lastIrq = 0;
        chip = 0;
        if (!init(version)) return -110;
        const int rc = read16(route.slave, route.chipReg, chip);
        if (rc) return rc;
        return chip == route.chipId ? 0 : -8;
    }

    // JD5516W has an 8-bit subaddress. Never send these commands using
    // the sensor's 16-bit address encoding or the EEPROM slave address.
    int writeLens(uint8_t reg, uint16_t value, bool dac) {
        if (!io.base || mode != ASTON_CAM_MODE_IMX890) return -19;
        if (dac ? (reg != 3 || value > 1023u) :
            ((reg != 2 && reg != 6 && reg != 7 && reg != 8) || value > 255u)) return -22;
        if (io.read(queue(kCciM0Q0CurWords)) != 0) return -16;
        const uint32_t data = dac ? (static_cast<uint32_t>(value >> 8) << 16)
                                      | (static_cast<uint32_t>(value & 0xffu) << 24)
                                  : static_cast<uint32_t>(value) << 16;
        io.write(queue(kCciM0Q0LoadData), setParam(0x0c));
        io.write(queue(kCciM0Q0LoadData), Lock);
        io.write(queue(kCciM0Q0LoadData), Write | ((dac ? 3u : 2u) << 4)
                 | (static_cast<uint32_t>(reg) << 8) | data);
        io.write(queue(kCciM0Q0LoadData), Unlock);
        io.write(queue(kCciM0Q0LoadData), Report | (1u << 8));
        return run(kCciIrqReport);
    }

    int writeReg(uint8_t addr7, uint16_t reg, uint16_t val, uint8_t valueBytes) {
        if (!io.base) return -5;
        if (valueBytes != 1 && valueBytes != 2) return -22;
        if (io.read(queue(kCciM0Q0CurWords)) != 0) return -16;
        io.write(queue(kCciM0Q0LoadData), setParam(addr7));
        io.write(queue(kCciM0Q0LoadData), Lock);
        const uint32_t len = static_cast<uint32_t>(2 + valueBytes);
        if (valueBytes == 1) {
            io.write(queue(kCciM0Q0LoadData), Write | (len << 4)
                     | (static_cast<uint32_t>(reg >> 8) << 8)
                     | (static_cast<uint32_t>(reg & 0xffu) << 16)
                     | (static_cast<uint32_t>(val & 0xffu) << 24));
        } else {
            io.write(queue(kCciM0Q0LoadData), Write | (len << 4)
                     | (static_cast<uint32_t>(reg >> 8) << 8)
                     | (static_cast<uint32_t>(reg & 0xffu) << 16)
                     | (static_cast<uint32_t>((val >> 8) & 0xffu) << 24));
            io.write(queue(kCciM0Q0LoadData), static_cast<uint32_t>(val & 0xffu));
        }
        io.write(queue(kCciM0Q0LoadData), Unlock);
        io.write(queue(kCciM0Q0LoadData), Report | (1u << 8));
        return run(second() ? 1u << 16 : kCciIrqReport);
    }
};

// Only the streaming QTech IMX890 on CCI0 master 0 has this actuator.
// All calls are serialized by the engine lock. A failed operation is
// latched until power-down and never becomes a sensor grab failure.
struct WideFocus {
    AstonCamFocus state{};

    static uint16_t le16(uint16_t word) {
        return static_cast<uint16_t>((word >> 8) | (word << 8));
    }

    int prepare(HardwareCci &cci) {
        uint16_t macro = 0, infinity = 0, reference = 0, valid = 0;
        int rc = cci.read16(0x50, 0x92, macro);
        if (!rc) rc = cci.read16(0x50, 0x94, infinity);
        if (!rc) rc = cci.read16(0x50, 0x96, reference);
        if (!rc) rc = cci.read16(0x50, 0x98, valid);
        if (rc) return rc;
        // GT24P128C2CSLI stores little-endian positions. Qualify the
        // measured module only. Reject blanks, other lenses and bad reads.
        if (le16(infinity) != 327 || le16(macro) != 766 || le16(reference) != 403 ||
            (valid >> 8) != 1) return -84;
        state.farCode = le16(infinity);
        state.nearCode = le16(macro);
        state.reference = le16(reference);
        // Power-up already provided VIO, VAF and the 10 ms settling time.
        // QTech imx890_jd5516w initSettings, verified against module 5b3ea9a0.
        const uint8_t setup[][2] = {{2,1}, {2,0}, {2,2}, {6,0x40}, {7,8}, {8,1}};
        for (const auto &pair : setup) {
            rc = cci.writeLens(pair[0], pair[1], false);
            if (rc) return rc;
            IODelay(100);
        }
        return 0;
    }

    int set(HardwareCci &cci, uint16_t chip, uint16_t target) {
        if (cci.mode != ASTON_CAM_MODE_IMX890 || chip != 0x0890) return -19;
        if (state.error) return state.error;
        if (!target) {
            if (state.position) return 0;
            state.error = prepare(cci);
            if (state.error) return state.error;
            target = state.reference;
        } else {
            if (!state.position || target < state.farCode || target > state.nearCode ||
                target > state.position + ASTON_FOCUS_MAX_STEP ||
                state.position > target + ASTON_FOCUS_MAX_STEP) return -22;
            if (target == state.position) return 0;
        }
        int rc = cci.writeLens(3, target, true);
        uint16_t readback = 0;
        if (!rc) rc = cci.read16(0x0c, 3, readback, true);
        if (!rc && readback != target) rc = -5;
        if (rc) return state.error = rc;
        state.position = target;
        ++state.moves;
        return 0;
    }

    void park(HardwareCci &cci, uint16_t chip) {
        // Return toward the calibrated infinity point before removing VAF.
        while (!state.error && state.position > state.farCode) {
            const uint16_t step = state.position - state.farCode;
            if (set(cci, chip, state.position - (step > 64 ? 64 : step))) break;
            IOSleep(7);
        }
        state = {};
    }
};

struct CamssPipeline {
    Mmio csid, vfe, csiphy, tpg, smmu;
    bool smmuOk = false;

    uint64_t mappedPhy = 0;
    bool mapAll(uint32_t mode = ASTON_CAM_MODE_IMX890) {
        const uint64_t base = routeFor(mode).phyBase;
        if (mappedPhy != base) {
            csiphy.close();
            mappedPhy = base;
        }
        return csid.open(kCsidLite0, 0x1000)
            && vfe.open(kVfeLite0, 0x1800)
            && csiphy.open(base, 0x2000)
            && tpg.open(kTpg13, 0x400)
            && smmu.open(kAppsSmmu, kSmmuSize);
    }

    int configureSmmu(uint64_t dmaPa, uint64_t bytes) {
        if (!smmu.base) return -5;
        AppsSmmuLock lock;
        if (!lock.ready()) return -102;
        struct smmu_io io = {&smmu, smmuRd, smmuWr};
        const uint16_t sids[2] = {kSmmuSidIfe0, kSmmuSidIfe1};
        for (uint16_t sid : sids) {
            struct smmu_plan plan = smmu_plan_bypass(&io, sid, dmaPa, bytes);
            if (plan.error) return -100;
            const char *err = smmu_configure_bypass(&io, &plan, sid);
            if (err) return -101;
        }
        smmuOk = true;
        return 0;
    }

    uint32_t readCsiphy2Version() {
        if (!csiphy.base) return 0;
        csiphy.write(0x1018, 0x02u);  // SHOW_REV_ID
        IODelay(10);
        const uint32_t b0 = csiphy.read(0x10e0) & 0xffu;
        const uint32_t b1 = csiphy.read(0x10e4) & 0xffu;
        const uint32_t b2 = csiphy.read(0x10e8) & 0xffu;
        const uint32_t b3 = csiphy.read(0x10ec) & 0xffu;
        return b0 | (b1 << 8) | (b2 << 16) | (b3 << 24);
    }

    void startVfe(uint64_t pa, uint32_t stride, uint32_t height) {
        vfe.write(kVfeBusCgcOverride, 0x7ffffffu);
        vfe.write(kVfeBusTestCtrl, 0u);
        const uint32_t frameIncr = (((stride + 15u) & ~15u) * height) >> 8;
        vfe.write(kVfeWm0FrameIncr, frameIncr);
        vfe.write(kVfeWm0ImgCfg0, 0xffffu);
        vfe.write(kVfeWm0ImgCfg2, 0xffffu);
        vfe.write(kVfeWm0Packer, 0u);
        vfe.write(kVfeWm0DropPer, 0u);
        vfe.write(kVfeWm0DropPat, 1u);
        vfe.write(kVfeWm0IrqSubPer, 0u);
        vfe.write(kVfeWm0IrqSubPat, 1u);
        vfe.write(kVfeWm0PrefetchCfg, 1u);
        vfe.write(kVfeWm0PrefetchMax, 0xffffffffu);
        vfe.write(kVfeWm0Addr, static_cast<uint32_t>(pa >> 8));
        vfe.write(kVfeWm0Cfg, (1u << 0) | (1u << 16));  // WM_CFG_EN | WM_CFG_MODE
    }

    void updateVfeAddr(uint64_t pa) {
        vfe.write(kVfeWm0Addr, static_cast<uint32_t>(pa >> 8));
        csid.write(kCsidRupAupCmd, (1u << 4) | (1u << 20));
    }

    void stopVfe() {
        if (vfe.base) vfe.write(kVfeWm0Cfg, 0u);
    }

    bool resetCsid() {
        csid.write(kCsidTopIrqClear, 1u);
        csid.write(kCsidIrqCmd, 1u);
        csid.write(kCsidTopIrqMask, 1u);
        csid.write(kCsidBufDoneClear, 1u << 1);
        csid.write(kCsidIrqCmd, 1u);
        csid.write(kCsidBufDoneMask, 1u << 1);
        csid.write(kCsidRstCfg, (1u << 0) | (1u << 4));
        csid.write(kCsidRstCmd, (1u << 0) | (1u << 2));
        const bool ok = csid.wait(kCsidTopIrqStatus, 1u, 1u, 2000, 25);
        csid.write(kCsidTopIrqClear, 1u);
        csid.write(kCsidIrqCmd, 1u);
        return ok;
    }

    void startCsid(bool isTpg, bool isCphy, uint32_t phyId, uint32_t laneCnt, uint32_t laneAssign, uint32_t dt) {
        // RDI0: timestamp, decode=0xf (payload only), VC=0, DT, DT_ID=0
        uint32_t rdi0Cfg0 = (1u << 6) | (1u << 8) | (0xfu << 12) | ((dt & 0x3fu) << 16);
        csid.write(kCsidRdi0Cfg0, rdi0Cfg0);
        csid.write(kCsidRdi0Cfg1, (1u << 15) | (1u << 10));  // PACKING_FORMAT_MIPI | PIX_STORE
        csid.write(kCsidRdi0SubPer, 0u);
        csid.write(kCsidRdi0SubPat, 1u);
        csid.write(kCsidRdi0Ctrl, 0u);
        csid.write(kCsidRdi0Cfg0, rdi0Cfg0 | (1u << 31));

        uint32_t rxCfg0 = ((laneCnt - 1u) & 0x3u) | ((laneAssign & 0xffffu) << 4);
        if (isTpg) {
            rxCfg0 |= (1u << 27) | (1u << 28);  // TPG_MUX_EN | TPG_MUX_SEL=1 (TPG13)
        } else {
            rxCfg0 |= ((phyId + 1u) << 20);
            if (isCphy) rxCfg0 |= (1u << 24);
        }
        csid.write(kCsidRxCfg0, rxCfg0);
        csid.write(kCsidRxCfg1, 1u);  // ECC_CORRECTION_EN
        csid.write(kCsidRdi0Ctrl, 1u);  // START_CMD
        csid.write(kCsidRupAupCmd, (1u << 4) | (1u << 20));
    }

    void stopCsid() {
        if (!csid.base) return;
        csid.write(kCsidRdi0Ctrl, 0u);
        csid.write(kCsidRdi0Cfg0, 0u);
        csid.write(kCsidBufDoneMask, 0u);
        csid.write(kCsidBufDoneClear, 0xffffffffu);
        csid.write(kCsidIrqCmd, 1u);
    }

    bool pollCsidBufDone(uint32_t &irqSnapshot) {
        const uint32_t bufDone = csid.read(kCsidBufDoneStatus);
        const uint32_t rxIrq = csid.read(kCsidRxIrqStatus);
        const uint32_t rdiIrq = csid.read(kCsidRdi0IrqStatus);
        irqSnapshot = (bufDone & 0xffffu) | ((rxIrq & 0xffffu) << 16);
        if (rxIrq) csid.write(kCsidRxIrqClear, rxIrq);
        if (rdiIrq) csid.write(kCsidRdi0IrqClear, rdiIrq);
        if (bufDone) csid.write(kCsidBufDoneClear, bufDone);
        if (rxIrq || rdiIrq || bufDone) csid.write(kCsidIrqCmd, 1u);
        return (bufDone & (1u << 1)) != 0;
    }

    void startTpg13(uint32_t width, uint32_t height, uint32_t dt) {
        tpg.write(kTpgCtrl, 0u);
        tpg.write(kTpgClear, 1u);
        tpg.write(kTpgVc0Cfg0, 0u);  // 1 active DT, continuous
        tpg.write(kTpgVc0Lfsr, 0x12345678u);
        const uint32_t hbi = (width * 10u * 545u + 3199u) / 3200u;
        const uint32_t vbi = (height * 10u) / 100u;
        tpg.write(kTpgVc0Hbi, hbi);
        tpg.write(kTpgVc0Vbi, vbi);
        tpg.write(kTpgVc0Bars, 0u);  // stationary Bayer bars
        tpg.write(kTpgVc0Dt0Cfg0, ((width & 0xffffu) << 16) | (height & 0xffffu));
        tpg.write(kTpgVc0Dt0Cfg1, dt & 0x3fu);
        // PJE110 FDT: qcom,cam-tpg1031. RAW10 is 2 at bit 28. Mode 4 generates random pixels.
        tpg.write(kTpgVc0Dt0Cfg2, (2u << 28) | 8u);
        tpg.write(kTpgCtrl, 1u | (3u << 4));  // TEST_EN | 4 lanes
    }

    void stopTpg13() {
        if (!tpg.base) return;
        tpg.write(kTpgCtrl, 0u);
        tpg.write(kTpgClear, 1u);
    }

    void startCsiphy2Cphy(uint32_t settleCnt) {
        // Software reset enter/exit (3-phase C-PHY)
        csiphy.write(0x1000, 0x01u);
        IOSleep(1);
        csiphy.write(0x1000, 0x0eu);
        IOSleep(3);

        // Common registers
        csiphy.write(0x1084, 0x00u);
        csiphy.write(0x108c, 0x00u);
        IODelay(1);
        csiphy.write(0x101c, 0x7au);
        csiphy.write(0x1018, 0x01u);  // COMMON_PWRDN_B
        csiphy.write(0x1014, 0x2au);  // CPHY lanes 0,1,2 (observed live 0x2a)

        for (const auto &r : kCsiphy3phV212) {
            csiphy.write(r.reg, r.val);
            if (r.delayUs) IODelay(r.delayUs);
        }
        for (const auto &r : kCsiphy212Datarate1p5Gsps) {
            uint32_t val = r.val;
            if (settleCnt && (r.reg == 0x020c || r.reg == 0x060c || r.reg == 0x0a0c)) {
                val = settleCnt & 0xffu;
            }
            csiphy.write(r.reg, val);
            if (r.delayUs) IODelay(r.delayUs);
        }
        for (uint32_t off = 0x102c; off <= 0x1054; off += 4) {
            csiphy.write(off, 0u);
        }
    }

    // CSIPHY 2.1.2 D-PHY. The clock lane occupies 0xe00. Data lanes
    // 0..3 are spaced by 0x400. Both phone modules use lane map 0x3210.
    void startDphy(uint32_t settleCnt) {
        csiphy.write(0x1000, 1);
        IOSleep(1);
        csiphy.write(0x1000, 2);
        csiphy.write(0x1084, 0);
        csiphy.write(0x108c, 0);
        IODelay(1);
        csiphy.write(0x101c, 0x7a);
        csiphy.write(0x1018, 1);
        csiphy.write(0x1014, 0xd5);
        constexpr uint32_t bases[] = {0xe00, 0, 0x400, 0x800, 0xc00};
        for (uint32_t b : bases) {
            csiphy.write(b + 0x94, 0);
            csiphy.write(b + 0xa0, 0);
            csiphy.write(b + 0x90, 0x0f);
            csiphy.write(b + 0x98, 8);
            csiphy.write(b + 0x94, 7);
            IODelay(1);
        }
        for (uint32_t b : bases) {
            const bool clock = b == 0xe00;
            csiphy.write(b + 0x30, 0);
            if (clock) csiphy.write(b + 0x28, 4);
            csiphy.write(b, clock ? 0x80 : 0x8e);
            if (clock) csiphy.write(b + 0x0c, 0xff);
            csiphy.write(b + 0x38, clock ? 0x1f : 0xfe);
            csiphy.write(b + 0x2c, 1);
            csiphy.write(b + 0x34, 0x0f);
            csiphy.write(b + 0x1c, 0x0a);
            csiphy.write(b + 0x14, 0x60);
            csiphy.write(b + 0x3c, 0xb8);
            csiphy.write(b + 4, 0x0c);
            csiphy.write(b + 0x20, 0);
            csiphy.write(b + 8, settleCnt);
            csiphy.write(b + 0x10, 0x52);
        }
        for (uint32_t off = 0x102c; off <= 0x1054; off += 4) csiphy.write(off, 0);
    }

    void stopCsiphy() {
        if (!csiphy.base) return;
        csiphy.write(0x1014, 0u);
        csiphy.write(0x1018, 0u);
        csiphy.write(0x1000, 0x01u);
    }
};

constexpr uint32_t kPreviewBytes = 5120u * 3072u;
static_assert(kPreviewBytes <= ASTON_CAM_MAX_FRAME_BYTES, "IMX890 RAW10 frame");

// Validate against the same geometry used by the sensor mode extractor.
bool cameraLayoutValid(const AstonCamStartReq &req) {
    AstonCamStartReq layout{};
    return aston_cam_layout(req.mode, &layout) && req.dt == layout.dt && req.bpp == layout.bpp
        && req.width == layout.width && req.height == layout.height
        && req.stride == layout.stride && req.frame_bytes == layout.frame_bytes
        && req.settle_cnt == layout.settle_cnt;
}

// The VFE takes one 40-bit physical base per frame, in units of 256 bytes.
// IOKit can describe a contiguous allocation in multiple page lists.
int cameraDmaBase(IOBufferMemoryDescriptor *mem, uint32_t bytes, uint64_t &base) {
    constexpr uint64_t limit = 1ULL << 40;
    for (uint32_t offset = 0; offset < bytes;) {
        addr64_t length = 0;
        const uint64_t pa = mem->getPhysicalSegment(offset, &length, kIOMemoryMapperNone);
        if (!pa || !length || length > bytes - offset) return -123;
        if (!offset) {
            if ((pa & 255u) || pa > limit - bytes) return -124;
            base = pa;
        } else if (pa != base + offset) {
            return -125;
        }
        offset += static_cast<uint32_t>(length);
    }
    return 0;
}

struct RuntimeEngine {
    IOLock *lock = nullptr;
    SensorPower power;
    HardwareCci cci;
    WideFocus focus;
    CamssPipeline camss;
    OSSharedPtr<IOBufferMemoryDescriptor> bufs[2];
    uint8_t *bufVirt[2] = {nullptr, nullptr};
    uint64_t bufPhys[2] = {0, 0};
    uint32_t bufCapBytes = 0;
    int bootBufferResult = 0;

    bool powered = false;
    bool streaming = false;
    bool workerRunning = false;
    bool stopRequested = false;
    uint32_t mode = ASTON_CAM_MODE_TPG;
    uint32_t width = 0, height = 0, dt = 0x2bu, stride = 0, frameBytes = 0;
    uint32_t activeWriteIdx = 0;
    uint32_t latestSeq = 0, latestBufIdx = 0, lastGrabbedSeq = 0;
    uint32_t latestNonZero = 0, latestHash = 0;
    uint64_t latestTimestampNs = 0;
    uint32_t csidIrqLast = 0, lastErr = 0;
    uint16_t sensorId = 0;
    uint32_t bootCciId = 0, bootCciVer = 0, bootCsiphyVer = 0;
    int bootCciResult = -19;
    uint32_t bootCciIrq = 0;
    uint32_t bootTpgFrames = 0, bootTpgNonZero = 0, bootTpgHash = 0;
    bool bootPll0Ok = false, bootSmmuOk = false;

    int ensureBuffers(uint32_t bytes) {
        if (!bytes || bytes > ASTON_CAM_MAX_FRAME_BYTES) return -22;
        const uint32_t aligned = (bytes + 4095u) & ~4095u;
        if (bufs[0] && bufs[1] && bufCapBytes >= aligned) return 0;

        // Keep the working TPG pair until both preview buffers are ready.
        IOBufferMemoryDescriptor *pending[2] = {};
        uint64_t phys[2] = {};
        uint8_t *virt[2] = {};
        for (int i = 0; i < 2; ++i) {
            const IOOptionBits options = static_cast<IOOptionBits>(kIODirectionInOut)
                                       | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous)
                                       | static_cast<IOOptionBits>(kIOMemoryMapperNone);
            auto *mem = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, options, aligned, 0xfffffff000ULL);
            int rc = 0;
            if (!mem) {
                rc = -120;
            } else if (mem->prepare() != kIOReturnSuccess) {
                mem->release();
                rc = -121;
            } else {
                pending[i] = mem;
                virt[i] = static_cast<uint8_t *>(mem->getBytesNoCopy());
                rc = virt[i] ? cameraDmaBase(mem, aligned, phys[i]) : -122;
            }
            if (rc) {
                for (auto *p : pending) {
                    if (!p) continue;
                    p->complete();
                    p->release();
                }
                return rc - i * 10;
            }
        }
        for (int i = 0; i < 2; ++i) {
            if (bufs[i]) bufs[i]->complete();
            bufs[i] = OSSharedPtr<IOBufferMemoryDescriptor>(pending[i], OSNoRetain);
            bufVirt[i] = virt[i];
            bufPhys[i] = phys[i];
        }
        bufCapBytes = aligned;
        return 0;
    }

    void fillStatus(AstonCamStatus *out) const {
        memset(out, 0, sizeof(*out));
        out->stage = aston_camera_probe_stats[0];
        out->chip_id = static_cast<uint32_t>(aston_camera_probe_stats[1]);
        out->native_cci_id = mode == ASTON_CAM_MODE_TPG ? bootCciId : sensorId;
        out->cci_ver = bootCciVer;
        out->pll0_ok = bootPll0Ok ? 1u : 0u;
        out->smmu_ok = bootSmmuOk ? 1u : 0u;
        out->tpg_frames = bootTpgFrames;
        out->tpg_nonzero = bootTpgNonZero;
        out->tpg_hash = bootTpgHash;
        out->csiphy2_ver = bootCsiphyVer;
        out->stream_active = streaming ? 1u : 0u;
        out->stream_mode = mode;
        out->frames_captured = latestSeq;
        out->last_err = lastErr;
        out->csid_irq_last = csidIrqLast;
        out->width = width;
        out->height = height;
        out->stride = stride;
        out->frame_bytes = frameBytes;
        out->frame_hash = latestHash;
    }
};

RuntimeEngine gEngine;

void captureWorker(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "aston-cam-cap");
    uint64_t lastFrameNs = nowNs();
    uint64_t lastKickNs = lastFrameNs;
    while (true) {
        IOLockLock(gEngine.lock);
        const bool keepGoing = gEngine.streaming && !gEngine.stopRequested;
        const uint32_t bytes = gEngine.frameBytes;
        const uint32_t curIdx = gEngine.activeWriteIdx;
        IOLockUnlock(gEngine.lock);
        if (!keepGoing) break;

        uint32_t irqSnap = 0;
        if (gEngine.camss.pollCsidBufDone(irqSnap)) {
            const uint32_t nextIdx = curIdx ^ 1u;
            // Program the alternate DMA address before invalidating/sampling the finished frame
            // so the VFE shadow registers latch cleanly inside the active frame blanking window.
            gEngine.camss.updateVfeAddr(gEngine.bufPhys[nextIdx]);

            cacheRange(gEngine.bufVirt[curIdx], bytes, 2);
            uint32_t nz = 0, h = 0;
            sampleBufferStats(gEngine.bufVirt[curIdx], bytes, nz, h);
            const uint64_t ts = nowNs();
            lastFrameNs = ts;
            lastKickNs = ts;

            IOLockLock(gEngine.lock);
            gEngine.activeWriteIdx = nextIdx;
            gEngine.latestBufIdx = curIdx;
            gEngine.latestSeq += 1u;
            gEngine.latestTimestampNs = ts;
            gEngine.latestNonZero = nz;
            gEngine.latestHash = h;
            gEngine.csidIrqLast = irqSnap;
            IOLockWakeup(gEngine.lock, &gEngine.latestSeq, false);
            IOLockUnlock(gEngine.lock);
        } else {
            const uint64_t now = nowNs();
            if (irqSnap) {
                IOLockLock(gEngine.lock);
                gEngine.csidIrqLast = irqSnap;
                IOLockUnlock(gEngine.lock);
            }
            if ((now - lastFrameNs) > 180000000ULL && (now - lastKickNs) > 180000000ULL) {
                gEngine.camss.updateVfeAddr(gEngine.bufPhys[curIdx]);
                lastKickNs = now;
            }
        }
        IOSleep(1);
    }

    IOLockLock(gEngine.lock);
    gEngine.workerRunning = false;
    IOLockWakeup(gEngine.lock, &gEngine.workerRunning, false);
    IOLockUnlock(gEngine.lock);
}

int identifyAndSelfTest() {
    if (!gEngine.power.resolveRails() || !gEngine.power.reset.open(117)
        || !gEngine.power.mclk.open(102) || !gEngine.power.vaf.open(52)) return -2;

    int rc = gEngine.power.powerSensorOn(true);
    aston_camera_probe_stats[0] = 3;
    if (rc) return rc;

    aston_camera_probe_stats[0] = 4;
    int idResult = -8;
    {
        SensorBus bus;
        if (!bus.sda.open(110) || !bus.scl.open(111)) return -2;
        for (unsigned attempt = 1; attempt <= 3; ++attempt) {
            uint16_t chip = 0;
            aston_camera_probe_stats[2] = static_cast<int32_t>(attempt);
            if (bus.readId(chip)) {
                aston_camera_probe_stats[1] = chip;
                if (chip == kExpectedChipId) {
                    idResult = 5;
                    break;
                }
            }
            IOSleep(2);
        }
    }

    // Stage 2 self-test: PLL0 + CAMSS clocks + HW CCI0 + CSIPHY2 + SMMU + TPG13 -> CSID-LITE0 -> VFE-LITE0 -> DDR
    if (gEngine.power.enableCamssClocks(true)) {
        gEngine.bootPll0Ok = gEngine.power.pll0Ok;
        if (gEngine.power.cciSda.open(110) && gEngine.power.cciScl.open(111)) {
            gEngine.power.cciSda.cciFunction();
            gEngine.power.cciScl.cciFunction();
            IODelay(10);
            uint32_t cciVer = 0;
            uint16_t nId = 0;
            gEngine.bootCciResult = gEngine.cci.identify(cciVer, nId);
            gEngine.bootCciIrq = gEngine.cci.lastIrq;
            if (gEngine.bootCciResult != -110) {
                aston_camera_probe_stats[14] = static_cast<int32_t>(cciVer);
                gEngine.bootCciVer = cciVer;
                SensorPower::setRpmhFlag(1u << 27);
                gEngine.bootCciId = nId;
                aston_camera_probe_stats[17] = static_cast<int32_t>(nId);
            }
        }

        if (gEngine.camss.mapAll()) {
            gEngine.bootCsiphyVer = gEngine.camss.readCsiphy2Version();
            aston_camera_probe_stats[19] = static_cast<int32_t>(gEngine.bootCsiphyVer);

            constexpr uint32_t kTestW = 640, kTestH = 480, kTestStride = 800, kTestBytes = kTestStride * kTestH;
            if (gEngine.ensureBuffers(kTestBytes) == 0) {
                memset(gEngine.bufVirt[0], 0xa5, kTestBytes);
                cacheRange(gEngine.bufVirt[0], kTestBytes, 1);
                const int smmuRc = gEngine.camss.configureSmmu(gEngine.bufPhys[0], gEngine.bufCapBytes);
                if (smmuRc == 0) {
                    gEngine.bootSmmuOk = true;
                    aston_camera_probe_stats[18] = 1;
                    (void)gEngine.camss.resetCsid();
                    gEngine.camss.startVfe(gEngine.bufPhys[0], kTestStride, kTestH);
                    gEngine.camss.startCsid(true, false, 0, 4, 0x3210u, 0x2bu);
                    gEngine.camss.startTpg13(kTestW, kTestH, 0x2bu);

                    uint32_t frames = 0, irqSnap = 0;
                    for (unsigned t = 0; t < 250 && frames < 2; ++t) {
                        if (gEngine.camss.pollCsidBufDone(irqSnap)) {
                            ++frames;
                        }
                        IOSleep(2);
                    }
                    gEngine.camss.stopTpg13();
                    gEngine.camss.stopCsid();
                    gEngine.camss.stopVfe();

                    cacheRange(gEngine.bufVirt[0], kTestBytes, 2);
                    uint32_t nz = 0, h = 0;
                    sampleBufferStats(gEngine.bufVirt[0], kTestBytes, nz, h);
                    gEngine.bootTpgFrames = frames;
                    gEngine.bootTpgNonZero = nz;
                    gEngine.bootTpgHash = h;
                    aston_camera_probe_stats[20] = static_cast<int32_t>(frames);
                    aston_camera_probe_stats[21] = static_cast<int32_t>(nz);
                    aston_camera_probe_stats[22] = static_cast<int32_t>(h);
                } else {
                    aston_camera_probe_stats[18] = smmuRc;
                }
            }
        }
    }

    return idResult;
}

void publishResult() {
    IOService *root = IOService::getServiceRoot();
    if (!root) return;
    IOService *report = new IOService;
    if (!report) return;
    if (report->init()) {
        report->setName("AstonCameraProbe");
        report->setProperty("ProbeStage", static_cast<uint32_t>(aston_camera_probe_stats[0]), 32);
        report->setProperty("ChipID", static_cast<uint32_t>(aston_camera_probe_stats[1]), 32);
        report->setProperty("Attempts", static_cast<uint32_t>(aston_camera_probe_stats[2]), 32);
        report->setProperty("TitanGDSCR", static_cast<uint32_t>(aston_camera_probe_stats[3]), 32);
        report->setProperty("TitanGdscAfter", static_cast<uint32_t>(aston_camera_probe_stats[11]), 32);
        report->setProperty("CameraAhbBefore", static_cast<uint32_t>(aston_camera_probe_stats[5]), 32);
        report->setProperty("CameraXoBefore", static_cast<uint32_t>(aston_camera_probe_stats[6]), 32);
        report->setProperty("CameraAhbAfter", static_cast<uint32_t>(aston_camera_probe_stats[7]), 32);
        report->setProperty("CameraXoAfter", static_cast<uint32_t>(aston_camera_probe_stats[8]), 32);
        report->setProperty("TitanCfgGDSCR", static_cast<uint32_t>(aston_camera_probe_stats[9]), 32);
        report->setProperty("Mclk2Branch", static_cast<uint32_t>(aston_camera_probe_stats[10]), 32);
        report->setProperty("RpmhVotes", static_cast<uint32_t>(aston_camera_probe_stats[12]), 32);
        report->setProperty("Mm0Mm1Before", static_cast<uint32_t>(aston_camera_probe_stats[13]), 32);
        report->setProperty("CciHwVersion", static_cast<uint32_t>(aston_camera_probe_stats[14]), 32);
        report->setProperty("AxiClks", static_cast<uint32_t>(aston_camera_probe_stats[15]), 32);
        report->setProperty("Pll0Ok", static_cast<uint32_t>(aston_camera_probe_stats[16]), 32);
        report->setProperty("NativeCciId", static_cast<uint32_t>(aston_camera_probe_stats[17]), 32);
        report->setProperty("CciResult", static_cast<uint32_t>(gEngine.bootCciResult), 32);
        report->setProperty("CciIrq", gEngine.bootCciIrq, 32);
        report->setProperty("PreviewBufferResult", static_cast<uint32_t>(gEngine.bootBufferResult), 32);
        report->setProperty("BufferCapacity", gEngine.bufCapBytes, 32);
        report->setProperty("SmmuOk", static_cast<uint32_t>(aston_camera_probe_stats[18]), 32);
        report->setProperty("Csiphy2Ver", static_cast<uint32_t>(aston_camera_probe_stats[19]), 32);
        report->setProperty("TpgFrames", static_cast<uint32_t>(aston_camera_probe_stats[20]), 32);
        report->setProperty("TpgNonZero", static_cast<uint32_t>(aston_camera_probe_stats[21]), 32);
        report->setProperty("TpgHash", static_cast<uint32_t>(aston_camera_probe_stats[22]), 32);
        report->setProperty("ServiceState", static_cast<uint32_t>(aston_camera_probe_stats[23]), 32);
        report->setProperty("CleanupComplete", aston_camera_probe_stats[4] == 1);
        if (report->attach(root)) report->registerService();
    }
    report->release();
}

bool publishCameraService() {
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) return false;
    aston_camera_service_static_init();
    if (OSMetaClass::postModLoad(handle)) return false;
    aston_camera_service_start();
    return true;
}

void run(void *, wait_result_t) {
    // Reserve before userspace fragments physical RAM. No sensor or clock
    // access until the normal rail-settling delay has elapsed.
    gEngine.bootBufferResult = gEngine.ensureBuffers(kPreviewBytes);
    IOLog("[aston-camera] preview buffers rc=%d bytes=%u\n", gEngine.bootBufferResult, gEngine.bufCapBytes);
    IOSleep(8000);
    gEngine.lock = IOLockAlloc();
    const int result = identifyAndSelfTest();
    aston_camera_probe_stats[4] = gEngine.power.stop() ? 1 : -1;
    aston_camera_probe_stats[0] = result;
    const bool svcOk = gEngine.lock && publishCameraService();
    aston_camera_probe_stats[23] = svcOk ? 1 : -1;
    publishResult();
    IOLog("[aston-camera] stage=%d id=0x%x attempts=%d titan=0x%x/0x%x ta=0x%x ahb=0x%x>0x%x xo=0x%x>0x%x mclk=0x%x rpmh=0x%x mm=0x%x cci=0x%x axi=0x%x pll0=%d ncci=0x%x smmu=%d phy=0x%x tpg=%d/%x/%x svc=%d cleanup=%d\n",
          result, static_cast<unsigned>(aston_camera_probe_stats[1]), aston_camera_probe_stats[2],
          static_cast<unsigned>(aston_camera_probe_stats[3]), static_cast<unsigned>(aston_camera_probe_stats[9]),
          static_cast<unsigned>(aston_camera_probe_stats[11]),
          static_cast<unsigned>(aston_camera_probe_stats[5]), static_cast<unsigned>(aston_camera_probe_stats[7]),
          static_cast<unsigned>(aston_camera_probe_stats[6]), static_cast<unsigned>(aston_camera_probe_stats[8]),
          static_cast<unsigned>(aston_camera_probe_stats[10]), static_cast<unsigned>(aston_camera_probe_stats[12]),
          static_cast<unsigned>(aston_camera_probe_stats[13]), static_cast<unsigned>(aston_camera_probe_stats[14]),
          static_cast<unsigned>(aston_camera_probe_stats[15]), aston_camera_probe_stats[16],
          static_cast<unsigned>(aston_camera_probe_stats[17]), aston_camera_probe_stats[18],
          static_cast<unsigned>(aston_camera_probe_stats[19]), aston_camera_probe_stats[20],
          static_cast<unsigned>(aston_camera_probe_stats[21]), static_cast<unsigned>(aston_camera_probe_stats[22]),
          aston_camera_probe_stats[23], aston_camera_probe_stats[4]);
}
}  // namespace

extern "C" IOBufferMemoryDescriptor *aston_camera_memory(uint32_t type) {
    if (!gEngine.lock || type > 1) return nullptr;
    IOLockLock(gEngine.lock);
    IOBufferMemoryDescriptor *m = gEngine.streaming ? gEngine.bufs[type].get() : nullptr;
    if (m) m->retain();
    IOLockUnlock(gEngine.lock);
    return m;
}

extern "C" int aston_camera_get_status(AstonCamStatus *out) {
    if (!out || !gEngine.lock) return -1;
    IOLockLock(gEngine.lock);
    gEngine.fillStatus(out);
    IOLockUnlock(gEngine.lock);
    return 0;
}

extern "C" int aston_camera_power_on(uint32_t mode, AstonCamStatus *out) {
    if (!out || !gEngine.lock || mode >= ASTON_CAM_MODE_COUNT) return -22;
    IOLockLock(gEngine.lock);
    if (gEngine.streaming || gEngine.workerRunning) {
        gEngine.fillStatus(out);
        IOLockUnlock(gEngine.lock);
        return -16;
    }
    // Never attribute a previous TPG frame to a failed sensor start.
    gEngine.latestSeq = gEngine.latestHash = gEngine.csidIrqLast = 0;
    gEngine.lastGrabbedSeq = gEngine.latestNonZero = 0;
    gEngine.width = gEngine.height = gEngine.stride = gEngine.frameBytes = 0;
    if (gEngine.powered) {
        gEngine.focus.park(gEngine.cci, gEngine.sensorId);
        (void)gEngine.power.stop();
        gEngine.powered = false;
    }
    const bool withSensor = mode != ASTON_CAM_MODE_TPG;
    const auto &route = routeFor(mode);
    gEngine.mode = mode;
    gEngine.sensorId = 0;
    int rc = gEngine.power.powerSensorOn(withSensor, mode);
    if (rc == 0) {
        if (!gEngine.power.enableCamssClocks(withSensor)) {
            rc = -70;
        } else if (!gEngine.camss.mapAll(mode)) {
            rc = -71;
        } else if (withSensor) {
            if (!gEngine.power.cciSda.open(route.sda) || !gEngine.power.cciScl.open(route.scl)) {
                rc = -2;
            } else {
                gEngine.power.cciSda.cciFunction(route.master != 0);
                gEngine.power.cciScl.cciFunction(route.master != 0);
                IODelay(10);
                uint32_t ver = 0;
                rc = gEngine.cci.identify(ver, gEngine.sensorId, mode);
                if ((rc == -60 || rc == -6) && mode == ASTON_CAM_MODE_S5K3P9) {
                    // Cold CCI1 can need another fast-mode transaction after reset.
                    IOSleep(10);
                    rc = gEngine.cci.identify(ver, gEngine.sensorId, mode);
                }
            }
        }
    }
    if (rc == 0) {
        gEngine.mode = mode;
        gEngine.powered = true;
        gEngine.lastErr = 0;
    } else {
        gEngine.lastErr = static_cast<uint32_t>(rc);
        (void)gEngine.power.stop();
        gEngine.powered = false;
    }
    gEngine.fillStatus(out);
    IOLockUnlock(gEngine.lock);
    return rc;
}

extern "C" int aston_camera_cci_write_batch(const AstonCamRegWrite *writes, uint32_t count) {
    if (!writes || !count || count > ASTON_CAM_MAX_BATCH || !gEngine.lock) return -22;
    IOLockLock(gEngine.lock);
    if (!gEngine.powered || gEngine.mode == ASTON_CAM_MODE_TPG || !gEngine.cci.io.base) {
        IOLockUnlock(gEngine.lock);
        return -19;
    }
    int rc = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const auto &w = writes[i];
        rc = gEngine.cci.writeReg(routeFor(gEngine.mode).slave, w.reg, w.val, w.value_bytes);
        if (rc != 0) {
            gEngine.lastErr = static_cast<uint32_t>(rc);
            break;
        }
        if (w.delay_us >= 1000u) IOSleep(w.delay_us / 1000u);
        else if (w.delay_us) IODelay(w.delay_us);
    }
    IOLockUnlock(gEngine.lock);
    return rc;
}

extern "C" int aston_camera_cci_read16(uint16_t reg, uint16_t *val_out) {
    if (!val_out || !gEngine.lock) return -22;
    IOLockLock(gEngine.lock);
    if (!gEngine.powered || gEngine.mode == ASTON_CAM_MODE_TPG || !gEngine.cci.io.base) {
        IOLockUnlock(gEngine.lock);
        return -19;
    }
    const int rc = gEngine.cci.read16(routeFor(gEngine.mode).slave, reg, *val_out);
    IOLockUnlock(gEngine.lock);
    return rc;
}

extern "C" int aston_camera_focus(uint16_t target, AstonCamFocus *out) {
    if (!out || !gEngine.lock) return -22;
    IOLockLock(gEngine.lock);
    if (!gEngine.powered || !gEngine.streaming || gEngine.stopRequested ||
        gEngine.mode != ASTON_CAM_MODE_IMX890 || gEngine.sensorId != 0x0890) {
        IOLockUnlock(gEngine.lock);
        return -19;
    }
    const int rc = gEngine.focus.set(gEngine.cci, gEngine.sensorId, target);
    *out = gEngine.focus.state;
    out->error = rc;
    IOLockUnlock(gEngine.lock);
    return 0;
}

extern "C" int aston_camera_start_stream(const AstonCamStartReq *req, AstonCamStatus *out) {
    if (!req || !out || !gEngine.lock) return -22;
    IOLockLock(gEngine.lock);
    if (!gEngine.powered) {
        gEngine.fillStatus(out);
        IOLockUnlock(gEngine.lock);
        return -19;
    }
    if (gEngine.streaming || gEngine.workerRunning) {
        gEngine.fillStatus(out);
        IOLockUnlock(gEngine.lock);
        return -16;
    }
    if (req->mode != gEngine.mode || !cameraLayoutValid(*req)) {
        gEngine.lastErr = static_cast<uint32_t>(-22);
        gEngine.fillStatus(out);
        IOLockUnlock(gEngine.lock);
        return -22;
    }
    const int bufferRc = gEngine.ensureBuffers(req->frame_bytes);
    if (bufferRc) {
        gEngine.lastErr = static_cast<uint32_t>(bufferRc);
        gEngine.fillStatus(out);
        IOLockUnlock(gEngine.lock);
        return bufferRc;
    }
    for (int i = 0; i < 2; ++i) {
        // Userspace maps the entire descriptor, even for the smaller TPG.
        memset(gEngine.bufVirt[i], 0, gEngine.bufCapBytes);
        cacheRange(gEngine.bufVirt[i], gEngine.bufCapBytes, 1);
        const int smmuRc = gEngine.camss.configureSmmu(gEngine.bufPhys[i], gEngine.bufCapBytes);
        if (smmuRc != 0) {
            gEngine.lastErr = static_cast<uint32_t>(smmuRc);
            gEngine.fillStatus(out);
            IOLockUnlock(gEngine.lock);
            return smmuRc;
        }
    }

    gEngine.mode = req->mode;
    gEngine.width = req->width;
    gEngine.height = req->height;
    gEngine.dt = req->dt ? req->dt : 0x2bu;
    gEngine.stride = req->stride;
    gEngine.frameBytes = req->frame_bytes;
    gEngine.activeWriteIdx = 0;
    gEngine.latestSeq = 0;
    gEngine.lastGrabbedSeq = 0;
    gEngine.latestBufIdx = 0;
    gEngine.latestNonZero = 0;
    gEngine.latestHash = 0;
    gEngine.csidIrqLast = 0;
    gEngine.stopRequested = false;

    (void)gEngine.camss.resetCsid();
    gEngine.camss.startVfe(gEngine.bufPhys[0], gEngine.stride, gEngine.height);
    if (req->mode == ASTON_CAM_MODE_TPG) {
        gEngine.camss.startCsid(true, false, 0, 4, 0x3210u, gEngine.dt);
        gEngine.camss.startTpg13(gEngine.width, gEngine.height, gEngine.dt);
    } else if (req->mode == ASTON_CAM_MODE_IMX890) {
        gEngine.camss.startCsid(false, true, 2, 3, 0x210u, gEngine.dt);
        gEngine.camss.startCsiphy2Cphy(req->settle_cnt);
    } else {
        gEngine.camss.startCsid(false, false, routeFor(req->mode).phy, 4, 0x3210u, gEngine.dt);
        gEngine.camss.startDphy(req->settle_cnt);
    }

    gEngine.streaming = true;
    gEngine.workerRunning = true;
    thread_t thread;
    if (kernel_thread_start(captureWorker, nullptr, &thread) == KERN_SUCCESS) {
        thread_deallocate(thread);
    } else {
        gEngine.streaming = false;
        gEngine.workerRunning = false;
        gEngine.camss.stopTpg13();
        gEngine.camss.stopCsiphy();
        gEngine.camss.stopCsid();
        gEngine.camss.stopVfe();
        gEngine.lastErr = static_cast<uint32_t>(-103);
        gEngine.fillStatus(out);
        IOLockUnlock(gEngine.lock);
        return -103;
    }

    gEngine.lastErr = 0;
    gEngine.fillStatus(out);
    IOLockUnlock(gEngine.lock);
    return 0;
}

extern "C" int aston_camera_grab_frame(uint32_t timeout_ms, AstonCamFrameInfo *out) {
    if (!out || !gEngine.lock) return -22;
    memset(out, 0, sizeof(*out));
    IOLockLock(gEngine.lock);
    if (!gEngine.streaming) {
        IOLockUnlock(gEngine.lock);
        return -19;
    }
    const uint32_t targetSeq = gEngine.lastGrabbedSeq;
    if (gEngine.latestSeq <= targetSeq && timeout_ms > 0) {
        uint64_t deadline = 0;
        clock_interval_to_deadline(timeout_ms, kMillisecondScale, &deadline);
        while (gEngine.streaming && gEngine.latestSeq <= targetSeq) {
            const wait_result_t wr = IOLockSleepDeadline(gEngine.lock, &gEngine.latestSeq, deadline, THREAD_UNINT);
            if (wr == THREAD_TIMED_OUT) break;
        }
    }
    if (gEngine.latestSeq == targetSeq || !gEngine.streaming) {
        IOLockUnlock(gEngine.lock);
        return -60;
    }
    const uint32_t idx = gEngine.latestBufIdx & 1u;
    cacheRange(gEngine.bufVirt[idx], gEngine.frameBytes, 2);
    gEngine.lastGrabbedSeq = gEngine.latestSeq;
    out->seq = gEngine.latestSeq;
    out->buf_idx = idx;
    out->bytes = gEngine.frameBytes;
    out->status = gEngine.csidIrqLast;
    out->timestamp_ns = gEngine.latestTimestampNs;
    out->nonzero_bytes = gEngine.latestNonZero;
    out->fnv1a = gEngine.latestHash;
    IOLockUnlock(gEngine.lock);
    return 0;
}

extern "C" int aston_camera_stop_stream(AstonCamStatus *out) {
    if (!gEngine.lock) return -19;
    IOLockLock(gEngine.lock);
    if (gEngine.streaming) {
        gEngine.stopRequested = true;
        gEngine.streaming = false;
        IOLockWakeup(gEngine.lock, &gEngine.latestSeq, false);
        while (gEngine.workerRunning) {
            uint64_t deadline = 0;
            clock_interval_to_deadline(50, kMillisecondScale, &deadline);
            (void)IOLockSleepDeadline(gEngine.lock, &gEngine.workerRunning, deadline, THREAD_UNINT);
        }
        gEngine.camss.stopTpg13();
        gEngine.camss.stopCsiphy();
        gEngine.camss.stopCsid();
        gEngine.camss.stopVfe();
    }
    if (gEngine.powered) {
        gEngine.focus.park(gEngine.cci, gEngine.sensorId);
        (void)gEngine.power.stop();
        gEngine.powered = false;
    }
    if (out) gEngine.fillStatus(out);
    IOLockUnlock(gEngine.lock);
    return 0;
}

extern "C" void aston_camera_probe(void) {
    unsigned requested = 0;
    if (!PE_parse_boot_argn("aston-camera", &requested, sizeof requested) || requested != 1
        || aston_camera_probe_stats[0]) return;
    aston_camera_probe_stats[0] = 1;
    thread_t thread;
    if (kernel_thread_start(run, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
    else aston_camera_probe_stats[0] = -1;
}
