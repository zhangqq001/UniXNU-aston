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
extern "C" { volatile int32_t aston_camera_probe_stats[11]; }

namespace {
constexpr uint64_t kTlmm = 0x0f100000, kCamCc = 0x0ade0000, kGccCameraPage = 0x00126000;
constexpr uint64_t kCommandDb = 0x81c60000, kRsc = 0x17a20000;
constexpr uint32_t kCommandDbSize = 0x20000, kTcsBase = 0xd00, kTcs = 2;
constexpr uint32_t kGccAhb = 0x004, kGccXo = 0x028, kTitanGdsc = 0x14058;
constexpr uint32_t kCamGdscClk = 0x1419c, kCamSleepClk = 0x142cc;
constexpr uint32_t kMclk2Rcg = 0x15260, kMclk2Branch = 0x1538c;
constexpr uint32_t kClockOff = 1u << 31, kPowerOn = 1u << 31, kGpioOutput = 1u << 9;
constexpr uint32_t kGdscUp = 1u << 16, kGdscDown = 1u << 15;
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
    uint32_t oldGccAhb = 0, oldGccXo = 0, oldGdsc = 0, oldRcg = 0, oldMclk = 0;
    uint32_t oldCamGdscClk = 0, oldCamSleepClk = 0;
    bool changedGccAhb = false, changedGccXo = false, changedGdsc = false, changedRcg = false, changedMclk = false;
    bool changedCamGdscClk = false, changedCamSleepClk = false;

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
        IOFreeData(buffer, kCommandDbSize);
        layout = qcom_rsc_layout(rsc.read(0));
        return valid;
    }

    bool vote(Rail &rail, bool enable) {
        if (!enable && !rail.enabled) return true;
        AppsSmmuLock lock;
        if (!lock.ready()) return false;
        const uint32_t offset = kTcsBase + layout.tcs_stride * kTcs;
        if (!rsc.read(offset + layout.status) || rsc.read(offset + layout.control)
            || rsc.read(offset + layout.cmd_enable)) return false;
        const uint32_t addresses[] = {rail.address, rail.address + 4};
        const uint32_t values[] = {rail.millivolts, enable ? 1u : 0u};
        QcomRpmhWrite writes[16];
        const unsigned skip = enable ? 0 : 1;
        const unsigned count = qcom_rpmh_active_request(&layout, kTcs, addresses + skip, values + skip, 2 - skip, writes, 16);
        if (!count) return false;
        if (enable) rail.enabled = true;
        for (unsigned i = 0; i < count; ++i) rsc.write(kTcsBase + writes[i].offset, writes[i].value);
        IODelay(100);
        if (!rsc.wait(offset + layout.status, 1, 1)) return false;
        const unsigned finish = qcom_rpmh_finish(&layout, kTcs, writes, 16);
        for (unsigned i = 0; i < finish; ++i) rsc.write(kTcsBase + writes[i].offset, writes[i].value);
        rail.enabled = enable;
        return true;
    }

    bool requestBranch(uint32_t offset, uint32_t saved, bool &changed) {
        if (saved & 1) return true;
        if (!sm8550_gcc_update32) return false;
        const bool written = sm8550_gcc_update32(gcc.base + offset / 4, 0, 1);
        changed = (gcc.read(offset) & 1) != 0;
        return written && changed;
    }

    int enableMclk() {
        if (!gcc.open(kGccCameraPage, 0x1000) || !cam.open(kCamCc, 0x20000)) return -71;
        oldGccAhb = gcc.read(kGccAhb);
        oldGccXo = gcc.read(kGccXo);
        aston_camera_probe_stats[5] = static_cast<int32_t>(oldGccAhb);
        aston_camera_probe_stats[6] = static_cast<int32_t>(oldGccXo);
        // Request both CAMCC interface clocks before polling either branch.
        const bool xoRequested = requestBranch(kGccXo, oldGccXo, changedGccXo);
        const bool ahbRequested = requestBranch(kGccAhb, oldGccAhb, changedGccAhb);
        const bool xoActive = xoRequested && gcc.wait(kGccXo, kClockOff, 0);
        const bool ahbActive = ahbRequested
            && ((gcc.read(kGccAhb) & kCameraAhbHwCg) || gcc.wait(kGccAhb, kClockOff, 0));
        aston_camera_probe_stats[7] = static_cast<int32_t>(gcc.read(kGccAhb));
        aston_camera_probe_stats[8] = static_cast<int32_t>(gcc.read(kGccXo));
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
        IODelay(10);
        oldGdsc = cam.read(kTitanGdsc);
        const uint32_t gdscConfig = cam.read(kTitanGdsc + 4);
        aston_camera_probe_stats[3] = static_cast<int32_t>(oldGdsc);
        aston_camera_probe_stats[9] = static_cast<int32_t>(gdscConfig);
        if (oldGdsc == UINT32_MAX || gdscConfig == UINT32_MAX) return -74;
        if (!(oldGdsc & kPowerOn) && !(gdscConfig & kGdscUp)) {
            if (oldGdsc & 1) {
                changedGdsc = true;
                cam.write(kTitanGdsc, oldGdsc & ~1u);
            }
            const bool on = cam.wait(kTitanGdsc + 4, kGdscUp, kGdscUp)
                || (cam.read(kTitanGdsc) & kPowerOn);
            aston_camera_probe_stats[9] = static_cast<int32_t>(cam.read(kTitanGdsc + 4));
            if (!on) return -75;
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
        if (changedGccXo) clean = sm8550_gcc_update32(gcc.base + kGccXo / 4, 1, oldGccXo & 1) && clean;
        if (changedGccAhb) clean = sm8550_gcc_update32(gcc.base + kGccAhb / 4, 1, oldGccAhb & 1) && clean;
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
    for (unsigned attempt = 1; attempt <= 3; ++attempt) {
        uint16_t chip = 0;
        aston_camera_probe_stats[2] = static_cast<int32_t>(attempt);
        if (bus.readId(chip)) {
            aston_camera_probe_stats[1] = chip;
            if (chip == kExpectedChipId) return 5;
        }
        IOSleep(2);
    }
    return -8;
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
        report->setProperty("CameraAhbBefore", static_cast<uint32_t>(aston_camera_probe_stats[5]), 32);
        report->setProperty("CameraXoBefore", static_cast<uint32_t>(aston_camera_probe_stats[6]), 32);
        report->setProperty("CameraAhbAfter", static_cast<uint32_t>(aston_camera_probe_stats[7]), 32);
        report->setProperty("CameraXoAfter", static_cast<uint32_t>(aston_camera_probe_stats[8]), 32);
        report->setProperty("TitanCfgGDSCR", static_cast<uint32_t>(aston_camera_probe_stats[9]), 32);
        report->setProperty("Mclk2Branch", static_cast<uint32_t>(aston_camera_probe_stats[10]), 32);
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
    IOLog("[aston-camera] stage=%d id=0x%x attempts=%d titan=0x%x/0x%x ahb=0x%x>0x%x xo=0x%x>0x%x mclk=0x%x cleanup=%d\n",
          result, static_cast<unsigned>(aston_camera_probe_stats[1]), aston_camera_probe_stats[2],
          static_cast<unsigned>(aston_camera_probe_stats[3]), static_cast<unsigned>(aston_camera_probe_stats[9]),
          static_cast<unsigned>(aston_camera_probe_stats[5]), static_cast<unsigned>(aston_camera_probe_stats[7]),
          static_cast<unsigned>(aston_camera_probe_stats[6]), static_cast<unsigned>(aston_camera_probe_stats[8]),
          static_cast<unsigned>(aston_camera_probe_stats[10]), aston_camera_probe_stats[4]);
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
