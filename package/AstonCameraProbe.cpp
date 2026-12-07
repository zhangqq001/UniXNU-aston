// SPDX-License-Identifier: BSD-2-Clause-Patent
// Rear IMX890 identification on PJE110. Board wiring and rail order come from
// the live Android DT and captured regulator trace. CAMCC offsets match the
// SM8550 Linux clock driver. The sensor bus is driven open-drain for this
// diagnostic so CCI's command queues are independent of the first ID test.
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <kern/thread.h>
#include <libkern/c++/OSSharedPtr.h>
#include <pexpert/pexpert.h>
#include "AppsSmmuLock.h"
#include "QcomRpmh.h"

extern "C" bool sm8550_gcc_update32(volatile uint32_t *, uint32_t, uint32_t) __attribute__((weak_import));
extern "C" { volatile int32_t aston_camera_probe_stats[16]; }

namespace {
constexpr uint64_t kTlmm = 0x0f100000, kCamCc = 0x0ade0000, kCci0 = 0x0ac15000, kGccCameraPage = 0x00126000;
constexpr uint64_t kCommandDb = 0x81c60000, kRsc = 0x17a20000;
constexpr uint32_t kCommandDbSize = 0x20000, kTcsBase = 0xd00, kTcs = 2;
constexpr uint32_t kGccAhb = 0x004, kGccHfAxi = 0x010, kGccSfAxi = 0x01c, kGccXo = 0x028;
constexpr uint32_t kCamSlowAhbRcg = 0x10148, kCamCci0Rcg = 0x13900, kCamCci0Branch = 0x13a2c;
constexpr uint32_t kCamCpasAhbBranch = 0x13c90, kCamnocAxiRcg = 0x13de0, kCamnocAxiBranch = 0x13f0c;
constexpr uint32_t kTitanGdsc = 0x14058, kCamCoreAhbBranch = 0x1406c;
constexpr uint32_t kCamGdscClk = 0x1419c, kCamSleepClk = 0x142cc;
constexpr uint32_t kMclk2Rcg = 0x15260, kMclk2Branch = 0x1538c;
constexpr uint32_t kClockOff = 1u << 31, kPowerOn = 1u << 31, kGpioOutput = 1u << 9;
constexpr uint32_t kGdscUp = 1u << 16, kGdscDown = 1u << 15;
constexpr uint32_t kVrmModeHpm = 7u;
constexpr uint32_t kBcmVoteOn = (1u << 30) | (1u << 29) | (1u << 14) | 1u;
constexpr uint32_t kBcmVoteOff = 1u << 30;
// The Kalama Android clock driver declares hardware clock gating on bit 1
// of GCC_CAMERA_AHB_CBCR. CLK_OFF can be high while the bus is idle.
constexpr uint32_t kCameraAhbHwCg = 1u << 1;
constexpr uint8_t kImx890 = 0x1a;
constexpr uint16_t kChipIdRegister = 0x0016, kExpectedChipId = 0x0890;

struct Mmio {
    OSSharedPtr<IOMemoryMap> map;
    volatile uint32_t *base = nullptr;

    bool open(uint64_t address, uint32_t size) {
        IODeviceMemory *memory = IODeviceMemory::withRange(address, size);
        if (!memory) return false;
        map = OSSharedPtr<IOMemoryMap>(memory->map(kIOMapAnywhere | kIOMapInhibitCache), OSNoRetain);
        memory->release();
        if (map) base = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
        return base != nullptr;
    }
    uint32_t read(uint32_t offset) const { return base[offset / 4]; }
    void write(uint32_t offset, uint32_t value) const {
        base[offset / 4] = value;
        __asm__ volatile("dsb sy" ::: "memory");
    }
    bool wait(uint32_t offset, uint32_t mask, uint32_t expected) const {
        for (unsigned n = 0; n < 200; ++n) {
            if ((read(offset) & mask) == expected) return true;
            IODelay(10);
        }
        return false;
    }
};

struct Pin {
    Mmio io;
    uint32_t savedConfig = 0, savedOutput = 0;
    bool changed = false;

    bool open(unsigned number) {
        if (!io.open(kTlmm + 0x1000 * number, 0x1000)) return false;
        savedConfig = io.read(0);
        savedOutput = io.read(4) & 2;
        return true;
    }
    void output(bool high) {
        changed = true;
        io.write(4, high ? 2 : 0);
        io.write(0, (savedConfig & ~0x3ffu) | kGpioOutput);
    }
    void clockFunction() {
        changed = true;
        io.write(0, (savedConfig & ~0x3ffu) | (1u << 2) | (1u << 6));
    }
    void releaseLine(bool release) {
        changed = true;
        io.write(4, 0);
        io.write(0, (savedConfig & ~0x3ffu) | 3 | (release ? 0 : kGpioOutput));
    }
    bool high() const { return (io.read(4) & 1) != 0; }
    ~Pin() {
        if (!changed) return;
        io.write(4, savedOutput);
        io.write(0, savedConfig);
    }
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

struct Rail {
    const char *resource;
    uint32_t millivolts;
    uint32_t address = 0;
    bool enabled = false;
};

struct SensorPower {
    Rail vio{"ldob10", 1800}, vana{"ldom3", 2800}, custom1{"ldom5", 1800},
         digital{"ldom1", 1104}, custom2{"ldom7", 2800};
    Mmio gcc, cam, rsc;
    Pin reset, mclk, vaf;
    QcomRscLayout layout{};
    uint32_t mmcxAddr = 0, mxcAddr = 0, mm0Addr = 0, mm1Addr = 0;
    uint32_t mmcxTurboIdx = 0, mxcNomIdx = 0;
    bool votedMm1 = false;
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

    bool setRcgTcxo(uint32_t rcgOffset, uint32_t mask, uint32_t &savedCfg, bool &changed) {
        changed = false;
        savedCfg = cam.read(rcgOffset + 4);
        if ((savedCfg & mask) == 1u) return true;
        if (!cam.wait(rcgOffset, 1, 0)) return false;
        cam.write(rcgOffset + 4, (savedCfg & ~mask) | 1u);
        cam.write(rcgOffset, cam.read(rcgOffset) | 1u);
        if (!cam.wait(rcgOffset, 1, 0)) return false;
        changed = true;
        return true;
    }

    void restoreRcg(uint32_t rcgOffset, uint32_t savedCfg, bool changed) {
        if (!changed) return;
        cam.write(rcgOffset + 4, savedCfg);
        cam.write(rcgOffset, cam.read(rcgOffset) | 1u);
        (void)cam.wait(rcgOffset, 1, 0);
    }

    int enableMclk() {
        if (!gcc.open(kGccCameraPage, 0x1000) || !cam.open(kCamCc, 0x20000)) return -71;
        oldGccAhb = gcc.read(kGccAhb);
        oldGccHfAxi = gcc.read(kGccHfAxi);
        oldGccSfAxi = gcc.read(kGccSfAxi);
        oldGccXo = gcc.read(kGccXo);
        aston_camera_probe_stats[5] = static_cast<int32_t>(oldGccAhb);
        aston_camera_probe_stats[6] = static_cast<int32_t>(oldGccXo);
        // Request CAMCC interface and camera AXI branches before polling status.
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
            IODelay(10);
        }
        oldMclk = cam.read(kMclk2Branch);
        oldRcg = cam.read(kMclk2Rcg + 4);
        constexpr uint32_t kRcgFields = 0x371f;  // source, M/N mode, divider
        if ((oldRcg & kRcgFields) != 1) {
            if ((oldMclk & 1) || !cam.wait(kMclk2Rcg, 1, 0)) return -76;
            changedRcg = true;
            cam.write(kMclk2Rcg + 4, (oldRcg & ~kRcgFields) | 1);  // TCXO at 19.2 MHz
            cam.write(kMclk2Rcg, cam.read(kMclk2Rcg) | 1);
            if (!cam.wait(kMclk2Rcg, 1, 0)) return -77;
        }
        mclk.clockFunction();
        if (!(oldMclk & 1)) {
            changedMclk = true;
            cam.write(kMclk2Branch, oldMclk | 1);
        }
        const bool clocked = cam.wait(kMclk2Branch, kClockOff, 0);
        aston_camera_probe_stats[10] = static_cast<int32_t>(cam.read(kMclk2Branch));
        return clocked ? 0 : -78;
    }

    void probeCci0() {
        if (!cam.base) return;
        const uint32_t oldCoreAhb = cam.read(kCamCoreAhbBranch);
        const uint32_t oldCpasAhb = cam.read(kCamCpasAhbBranch);
        const uint32_t oldCamnocAxi = cam.read(kCamnocAxiBranch);
        const uint32_t oldCci0 = cam.read(kCamCci0Branch);
        uint32_t oldSlowAhbRcg = 0, oldCamnocAxiRcg = 0, oldCci0Rcg = 0;
        bool chSlowAhbRcg = false, chCamnocAxiRcg = false, chCci0Rcg = false;
        if (!(oldCoreAhb & 1u) && !(oldCpasAhb & 1u)) {
            (void)setRcgTcxo(kCamSlowAhbRcg, 0x371fu, oldSlowAhbRcg, chSlowAhbRcg);
        }
        if (!(oldCamnocAxi & 1u)) (void)setRcgTcxo(kCamnocAxiRcg, 0x071fu, oldCamnocAxiRcg, chCamnocAxiRcg);
        if (!(oldCci0 & 1u)) (void)setRcgTcxo(kCamCci0Rcg, 0x371fu, oldCci0Rcg, chCci0Rcg);
        bool chCoreAhb = false, chCpasAhb = false, chCamnocAxi = false, chCci0 = false;
        if (!(oldCoreAhb & 1u)) {
            chCoreAhb = true;
            cam.write(kCamCoreAhbBranch, oldCoreAhb | 1u);
            IODelay(20);
        }
        if (!(oldCpasAhb & 1u)) {
            chCpasAhb = true;
            cam.write(kCamCpasAhbBranch, oldCpasAhb | 1u);
        }
        if (!(oldCamnocAxi & 1u)) {
            chCamnocAxi = true;
            cam.write(kCamnocAxiBranch, oldCamnocAxi | 1u);
        }
        if (!(oldCci0 & 1u)) {
            chCci0 = true;
            cam.write(kCamCci0Branch, oldCci0 | 1u);
        }
        const bool cpasOk = cam.wait(kCamCpasAhbBranch, kClockOff, 0);
        const bool camnocOk = cam.wait(kCamnocAxiBranch, kClockOff, 0);
        const bool cci0Ok = cam.wait(kCamCci0Branch, kClockOff, 0);
        if (cpasOk) setRpmhFlag(1u << 24);
        if (camnocOk) setRpmhFlag(1u << 25);
        if (cci0Ok) setRpmhFlag(1u << 26);
        if (cpasOk && camnocOk && cci0Ok) {
            Mmio cci;
            if (cci.open(kCci0, 0x1000)) {
                setRpmhFlag(1u << 27);
                aston_camera_probe_stats[14] = static_cast<int32_t>(cci.read(0));
            }
        }
        if (chCci0) {
            cam.write(kCamCci0Branch, oldCci0);
            (void)cam.wait(kCamCci0Branch, kClockOff, kClockOff);
        }
        if (chCamnocAxi) {
            cam.write(kCamnocAxiBranch, oldCamnocAxi);
            (void)cam.wait(kCamnocAxiBranch, kClockOff, kClockOff);
        }
        if (chCpasAhb) {
            cam.write(kCamCpasAhbBranch, oldCpasAhb);
            (void)cam.wait(kCamCpasAhbBranch, kClockOff, kClockOff);
        }
        if (chCoreAhb) cam.write(kCamCoreAhbBranch, oldCoreAhb);
        restoreRcg(kCamCci0Rcg, oldCci0Rcg, chCci0Rcg);
        restoreRcg(kCamnocAxiRcg, oldCamnocAxiRcg, chCamnocAxiRcg);
        restoreRcg(kCamSlowAhbRcg, oldSlowAhbRcg, chSlowAhbRcg);
    }

    bool stop() {
        bool clean = true;
        if (reset.changed) reset.output(false);
        if (changedMclk) {
            cam.write(kMclk2Branch, oldMclk);
            clean = cam.wait(kMclk2Branch, kClockOff, kClockOff);
        }
        if (changedRcg) {
            cam.write(kMclk2Rcg + 4, oldRcg);
            cam.write(kMclk2Rcg, cam.read(kMclk2Rcg) | 1);
            clean = cam.wait(kMclk2Rcg, 1, 0) && clean;
        }
        if (changedGdsc) {
            cam.write(kTitanGdsc, oldGdsc);
            clean = (cam.wait(kTitanGdsc + 4, kGdscDown, kGdscDown)
                || !(cam.read(kTitanGdsc) & kPowerOn)) && clean;
        }
        if (changedCamSleepClk) {
            cam.write(kCamSleepClk, oldCamSleepClk);
            clean = cam.wait(kCamSleepClk, kClockOff, kClockOff) && clean;
        }
        if (changedCamGdscClk) {
            cam.write(kCamGdscClk, oldCamGdscClk);
            clean = cam.wait(kCamGdscClk, kClockOff, kClockOff) && clean;
        }
        if (changedGccSfAxi) clean = sm8550_gcc_update32(gcc.base + kGccSfAxi / 4, 1, oldGccSfAxi & 1) && clean;
        if (changedGccHfAxi) clean = sm8550_gcc_update32(gcc.base + kGccHfAxi / 4, 1, oldGccHfAxi & 1) && clean;
        if (changedGccXo) clean = sm8550_gcc_update32(gcc.base + kGccXo / 4, 1, oldGccXo & 1) && clean;
        if (changedGccAhb) clean = sm8550_gcc_update32(gcc.base + kGccAhb / 4, 1, oldGccAhb & 1) && clean;
        if (votedMm1) clean = voteSingle(mm1Addr, kBcmVoteOff) && clean;
        clean = vote(custom2, false) && clean;
        if (vaf.changed) vaf.output(false);
        IOSleep(1);
        clean = vote(digital, false) && clean;
        clean = vote(vana, false) && clean;
        clean = vote(custom1, false) && clean;
        clean = vote(vio, false) && clean;
        return clean;
    }
};

int identify(SensorPower &power, SensorBus &bus) {
    if (!power.resolveRails() || !power.reset.open(117) || !power.mclk.open(102)
        || !power.vaf.open(52) || !bus.sda.open(110) || !bus.scl.open(111)) return -2;
    power.reset.output(false);
    aston_camera_probe_stats[0] = 2;
    if (!power.vote(power.vio, true)) return -3;
    IOSleep(1);
    if (!power.vote(power.vana, true)) return -4;
    IOSleep(1);
    if (!power.vote(power.custom1, true) || !power.vote(power.digital, true)) return -5;
    power.vaf.output(true);
    IOSleep(1);
    if (!power.vote(power.custom2, true)) return -6;
    IOSleep(1);
    aston_camera_probe_stats[0] = 3;
    if (const int clockResult = power.enableMclk()) return clockResult;
    IOSleep(1);
    power.reset.output(true);
    IOSleep(10);
    aston_camera_probe_stats[0] = 4;
    int idResult = -8;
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
    power.probeCci0();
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
        report->setProperty("CleanupComplete", aston_camera_probe_stats[4] == 1);
        if (report->attach(root)) report->registerService();
    }
    report->release();
}

void run(void *, wait_result_t) {
    IOSleep(8000);
    SensorPower power;
    int result;
    {
        SensorBus bus;
        result = identify(power, bus);
    }
    aston_camera_probe_stats[4] = power.stop() ? 1 : -1;
    aston_camera_probe_stats[0] = result;
    publishResult();
    IOLog("[aston-camera] stage=%d id=0x%x attempts=%d titan=0x%x/0x%x ta=0x%x ahb=0x%x>0x%x xo=0x%x>0x%x mclk=0x%x rpmh=0x%x mm=0x%x cci=0x%x axi=0x%x cleanup=%d\n",
          result, static_cast<unsigned>(aston_camera_probe_stats[1]), aston_camera_probe_stats[2],
          static_cast<unsigned>(aston_camera_probe_stats[3]), static_cast<unsigned>(aston_camera_probe_stats[9]),
          static_cast<unsigned>(aston_camera_probe_stats[11]),
          static_cast<unsigned>(aston_camera_probe_stats[5]), static_cast<unsigned>(aston_camera_probe_stats[7]),
          static_cast<unsigned>(aston_camera_probe_stats[6]), static_cast<unsigned>(aston_camera_probe_stats[8]),
          static_cast<unsigned>(aston_camera_probe_stats[10]), static_cast<unsigned>(aston_camera_probe_stats[12]),
          static_cast<unsigned>(aston_camera_probe_stats[13]), static_cast<unsigned>(aston_camera_probe_stats[14]),
          static_cast<unsigned>(aston_camera_probe_stats[15]), aston_camera_probe_stats[4]);
}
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
