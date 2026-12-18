#!/usr/bin/env python3
"""Exercise CCI, TPG1031 and camera DMA setup with mock MMIO and descriptors."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
src = (ROOT / "package/AstonCameraProbe.cpp").read_text()


def section(first, after):
    start = src.index(first)
    return src[start:src.index(after, start)]


code = r"""
#include <cassert>
#include <cstdint>
#include <memory>
#include <vector>
#include "AstonCameraAbi.h"
#include "AstonCameraSurface.h"
#include "AstonCameraRecovery.h"
#include "AstonCameraColor.h"
#include "AstonCameraGuard.h"
#include "AstonCameraFrame.h"
#include "AstonCameraPreview.h"
#include "AstonCameraFocus.h"
#include <unistd.h>
static_assert(sizeof(AstonCamStatus) == 80, "status ABI");
static_assert(sizeof(AstonCamFocus) == 16, "focus ABI");
static void IODelay(unsigned) {}
static void IOSleep(unsigned) {}
""" + section("constexpr uint64_t kTlmm", "struct Mmio {") + r"""
struct Mmio {
    bool base = true;
    uint64_t mapped = 0;
    uint32_t reg[2048] = {};
    uint32_t done = 1, resetAck = 1u << 24;
    std::vector<uint32_t> queue, executed;
    std::vector<uint32_t> lensWrites;
    unsigned lensCode = 0, lensFault = 0, transactions = 0;
    bool simulateLens = false;
    bool open(uint64_t address, uint32_t len) {
        assert((address == 0xac15000 || address == 0xac16000 || address >= kTlmm) && len == 4096);
        if (!mapped) mapped = address;
        base = true;
        return base;
    }
    void close() { base = false; mapped = 0; }
    uint32_t read(unsigned off) const {
        if (off == 0x304 || off == 0x504) return queue.size();
        return reg[off/4];
    }
    void write(unsigned off, uint32_t value) {
        reg[off/4] = value;
        if (mapped >= kTlmm || !mapped) return; // PHY and TPG use the same offsets for other registers.
        switch (off) {
        case 0x004: reg[0xc0c/4] = resetAck; break;
        case 0x034: reg[0xc0c/4] = 1u << 25; break;
        case 0x510: case 0x310: queue.push_back(value); break;
        case 0xc08: reg[0xc0c/4] &= ~value; break;
        case 0x008:
            assert((value == 1 || value == 4) && reg[(value == 1 ? 0x300 : 0x500)/4] == queue.size());
            executed = queue;
            queue.clear();
            reg[0xc0c/4] = done;
            if (simulateLens) {
                ++transactions;
                assert(value == 1 && executed[1] == 6);
                uint32_t cmd = executed[2];
                if (executed[0] == 0x30501) {
                    assert(executed.size() == 5 && (cmd & 0xffffu) == 0x002b && executed[3] == 0x2a);
                    unsigned addr = cmd >> 16;
                    assert(addr == 0x92 || addr == 0x94 || addr == 0x96 || addr == 0x98);
                    unsigned word = addr == 0x92 ? 766 : addr == 0x94 ? 327 : addr == 0x96 ? 403 : 1;
                    reg[0x11c/4] = 1;
                    reg[0x118/4] = ((lensFault == 1 ? 0 : word) << 8) | 0x50;
                    reg[0xc0c/4] = 1;
                } else {
                    assert(executed[0] == 0x300c1);
                    if (cmd == 0x31b) {
                        assert(executed[3] == 0x2a && executed[4] == 7);
                        reg[0x118/4] = ((lensFault == 3 ? 0 : lensCode) << 8) | 0x0c;
                        reg[0xc0c/4] = 1;
                    } else {
                        assert(executed[3] == 7 && executed[4] == 0x108);
                        lensWrites.push_back(cmd);
                        if ((cmd & 0xffffu) == 0x339) lensCode = cmd >> 16;
                        reg[0xc0c/4] = lensFault == 2 ? 1u << 1 : 1u << 4;
                    }
                }
            }
            break;
        }
    }
};
""" + section("struct Pin {", "struct SensorBus {") + section("struct HardwareCci {", "struct CamssPipeline {") + r"""
struct TestPipeline {
    Mmio tpg, csiphy;
""" + section("    void startTpg13(", "    void startCsiphy2Cphy(") + section("    void startDphy(", "    void stopCsiphy(") + r"""
};

using addr64_t = uint64_t;
using IOOptionBits = unsigned;
constexpr unsigned kernel_task = 1, kIODirectionInOut = 3, kIOMemoryPhysicallyContiguous = 4,
                   kIOMemoryMapperNone = 8, kIOReturnSuccess = 0;
struct IOBufferMemoryDescriptor {
    static inline int calls = 0, failCall = 0, fault = 0, live = 0, prepared = 0;
    uint32_t size;
    int failure;
    bool wired = false;
    static IOBufferMemoryDescriptor *inTaskWithPhysicalMask(unsigned task, unsigned options,
                                                           uint32_t bytes, uint64_t mask) {
        assert(task == kernel_task && options == 15 && mask == 0xfffffff000ULL);
        assert(!(bytes & 4095u));
        const int f = ++calls == failCall ? fault : 0;
        if (f == 120) return nullptr;
        ++live;
        return new IOBufferMemoryDescriptor{bytes, f};
    }
    int prepare() {
        if (failure == 121) return -1;
        wired = true;
        ++prepared;
        return 0;
    }
    void complete() { assert(wired); wired = false; --prepared; }
    void release() { assert(!wired); --live; delete this; }
    void *getBytesNoCopy() { return failure == 122 ? nullptr : this; }
    uint64_t getPhysicalSegment(uint32_t off, addr64_t *len, unsigned options) {
        assert(wired && options == kIOMemoryMapperNone && off < size);
        *len = size - off > (1u << 20) ? (1u << 20) : size - off;
        if (failure == 123) *len = 0;
        if (failure == 124) return (1ULL << 40) - 4096;
        return 0x120000000ULL + off + (failure == 125 && off ? 4096 : 0);
    }
};
template <class T> using OSSharedPtr = std::shared_ptr<T>;
static void OSNoRetain(IOBufferMemoryDescriptor *p) { p->release(); }
""" + section("constexpr uint32_t kPreviewBytes", "struct RuntimeEngine {") + r"""
struct TestBuffers {
""" + section("    OSSharedPtr<IOBufferMemoryDescriptor> bufs", "    bool powered =") + section(
    "    int ensureBuffers(", "    void fillStatus(") + r"""
    ~TestBuffers() { for (auto &b : bufs) if (b) b->complete(); }
};

void testBuffers() {
    using Mem = IOBufferMemoryDescriptor;
    AstonCamStartReq sensor{1,4096,3072,0x2b,10,5120,kPreviewBytes,0x2e};
    AstonCamStartReq tpg{0,640,480,0x2b,10,800,384000,0};
    assert(cameraLayoutValid(sensor) && cameraLayoutValid(tpg));
    sensor.frame_bytes = tpg.frame_bytes;
    assert(!cameraLayoutValid(sensor));
    tpg.stride = 0xffffffffu;
    assert(!cameraLayoutValid(tpg));
    TestBuffers b;
    assert(b.ensureBuffers(0) == -22 && b.ensureBuffers(0xffffffffu) == -22);
    assert(b.ensureBuffers(384000) == 0 && b.bufCapBytes == 385024);
    auto *old = b.bufs[0].get();
    for (int index = 0; index < 2; ++index) {
        for (int failure = 120; failure <= 125; ++failure) {
            Mem::failCall = Mem::calls + index + 1;
            Mem::fault = failure;
            assert(b.ensureBuffers(kPreviewBytes) == -failure - index * 10);
            assert(Mem::live == 2 && Mem::prepared == 2);
            assert(b.bufs[0].get() == old && b.ensureBuffers(384000) == 0);
        }
    }
    assert(b.ensureBuffers(kPreviewBytes) == 0 && b.bufCapBytes == 15728640u);
    assert(b.bufPhys[0] == 0x120000000ULL && Mem::prepared == 2 && Mem::live == 2);
    const int calls = Mem::calls;
    assert(b.ensureBuffers(384000) == 0 && b.ensureBuffers(kPreviewBytes) == 0);
    assert(Mem::calls == calls);
}
static void testColor() {
    assert(aston_camera_bayer(1) == 3 && aston_camera_bayer(2) == 2 && aston_camera_bayer(3) == 0);
    assert(aston_camera_pixel_index(0, 1, 5) == 1 && aston_camera_pixel_index(1, 1, 5) == 1);
    assert(aston_camera_pixel_index(3, 2, 8) == 2);
    assert(aston_camera_pixel_index(2, 0, 5) == 4 && aston_camera_pixel_index(2, 1, 5) == 3);
    assert(aston_camera_linear(0) == 0 && aston_camera_linear(63) == 0 && aston_camera_linear(64) == 0);
    assert(aston_camera_linear(65) == 1 && aston_camera_linear(1023) == 959);
    const uint8_t row[] = {0x40, 0x55, 0xAA, 0xFF, 0xE4, 0x01, 0x80, 0x00, 0xFF, 0x1B};
    const uint16_t px[] = {256, 341, 682, 1023, 7, 514, 1, 1020};
    for (uint32_t x = 0; x < 8; ++x) assert(aston_raw10_pixel(row, x) == px[x]);
    auto p0 = aston_camera_rgb(0, 11, 21, 41, 81);
    auto p1 = aston_camera_rgb(1, 12, 22, 42, 82);
    auto p2 = aston_camera_rgb(2, 13, 23, 43, 83);
    auto p3 = aston_camera_rgb(3, 14, 24, 44, 84);
    assert(p0.r == 11 && p0.g == 31 && p0.b == 81);
    assert(p1.r == 22 && p1.g == 47 && p1.b == 42);
    assert(p2.r == 43 && p2.g == 48 && p2.b == 23);
    assert(p3.r == 84 && p3.g == 34 && p3.b == 14);
}
static void testFrameHistory() {
    uint8_t pixels[16 * 24] = {};
    assert(aston_luma_grid(nullptr, 16, 16, 24) == 0);
    assert(aston_luma_grid(pixels, 16, 16, 15) == 0);
    assert(aston_luma_grid(pixels, 16, 16, SIZE_MAX) == 0);
    const uint32_t black = aston_luma_grid(pixels, 16, 16, 24);
    pixels[24 + 21] = 255;  // row padding
    assert(aston_luma_grid(pixels, 16, 16, 24) == black);
    pixels[24 + 1] = 100;
    assert(aston_luma_grid(pixels, 16, 16, 24) != black);

    AstonSurfaceHistory history{};
    assert(!aston_surface_slot(&history, 0));
    for (uint32_t id = 1; id <= AstonStampCapacity; ++id) {
        auto *slot = aston_surface_slot(&history, id);
        assert(slot && slot->surface == 0);
        *slot = {id, id * 3};
    }
    assert(aston_surface_slot(&history, 2)->seed == 6);
    auto *next = aston_surface_slot(&history, 700);
    assert(next->surface == 1);
    *next = {700, 5};
    assert(aston_surface_slot(&history, 700)->seed == 5);
    assert(aston_surface_slot(&history, 2)->seed == 6);
}
static void testStreamGuard() {
    AstonStreamGuard idle{};
    assert(aston_camera_poll(&idle, -1, -1) == AstonContinue);
    for (int i = 0; i < 4; ++i) assert(aston_camera_poll(&idle, 0, 0) == AstonContinue);
    AstonStreamGuard multi{};
    assert(aston_camera_poll(&multi, 2, 1) == AstonContinue);
    assert(aston_camera_poll(&multi, 5, 1) == AstonContinue);
    assert(aston_camera_poll(&multi, 0, 1) == AstonContinue);
    assert(aston_camera_poll(&multi, 0, 1) == AstonContinue);
    assert(aston_camera_poll(&multi, 4, 1) == AstonContinue);
    assert(aston_camera_poll(&multi, 0, 1) == AstonContinue);
    assert(aston_camera_poll(&multi, 0, 1) == AstonContinue);
    assert(aston_camera_poll(&multi, 0, 1) == AstonClose);
    AstonStreamGuard brief{};
    assert(aston_camera_poll(&brief, 1, 1) == AstonContinue);
    assert(aston_camera_poll(&brief, 0, 1) == AstonContinue);
    assert(aston_camera_poll(&brief, -1, 1) == AstonContinue);
    assert(aston_camera_poll(&brief, 0, 1) == AstonContinue);
    assert(aston_camera_poll(&brief, 0, 1) == AstonContinue);
    assert(aston_camera_poll(&brief, 1, 1) == AstonContinue);
    AstonStreamGuard view{};
    assert(aston_camera_poll(&view, 1, -1) == AstonContinue);
    assert(aston_camera_poll(&view, 1, 0) == AstonContinue);
    assert(aston_camera_poll(&view, 1, 0) == AstonContinue);
    assert(aston_camera_poll(&view, 1, 0) == AstonContinue);
    assert(aston_camera_poll(&view, 1, 0) == AstonContinue);
    assert(aston_camera_poll(&view, 1, 1) == AstonContinue);
    for (int i = 0; i < 3; ++i) assert(aston_camera_poll(&view, 1, 0) == AstonContinue);
    assert(aston_camera_poll(&view, 1, 0) == AstonPause);
    assert(aston_camera_poll(&view, 1, 0) == AstonContinue);
    assert(aston_camera_poll(&view, 1, -1) == AstonContinue);
    assert(aston_camera_poll(&view, -1, 1) == AstonContinue);
    assert(aston_camera_poll(&view, 1, 1) == AstonResume);
    assert(aston_camera_poll(&view, 2, 1) == AstonContinue);
    for (int i = 0; i < 3; ++i) assert(aston_camera_poll(&view, 1, 0) == AstonContinue);
    assert(aston_camera_poll(&view, 1, 0) == AstonPause);
    AstonStreamGuard prefer{};
    assert(aston_camera_poll(&prefer, 1, 1) == AstonContinue);
    assert(aston_camera_poll(&prefer, 1, 0) == AstonContinue);
    assert(aston_camera_poll(&prefer, 0, 0) == AstonContinue);
    assert(aston_camera_poll(&prefer, 0, 0) == AstonContinue);
    assert(aston_camera_poll(&prefer, 0, 0) == AstonClose);
}
// Synthetic 8x8 RAW10 with four solid quadrants. Check both ranges,
// Bayer ordering, row splitting, front rotation and interleaved Cb/Cr.
static void testPreview() {
    for (unsigned mode : {1u, 2u, 3u}) {
        AstonCamStartReq req = {};
        req.mode = mode;
        req.width = req.height = 8;
        req.stride = 10;
        uint8_t raw[80] = {};
        const unsigned channels[][4] = {{2, 1, 1, 0}, {1, 2, 0, 1}, {0, 1, 1, 2}};
        for (unsigned y = 0; y < 8; ++y) {
            for (unsigned x = 0; x < 8; ++x) {
                unsigned color = (y / 4) * 2 + x / 4;
                if (color != channels[mode - 1][(y % 2) * 2 + x % 2]) continue;
                raw[y * 10 + (x / 4) * 5 + x % 4] = 255;
                raw[y * 10 + (x / 4) * 5 + 4] |= 3u << ((x % 4) * 2);
            }
        }
        AstonPreviewLUT lut = {};
        lut.r[1023] = lut.g[1023] = lut.b[1023] = 255;
        for (int video : {0, 1}) {
            uint8_t dst[26] = {};
            dst[0] = dst[25] = 42;
            aston_preview_rows(raw, &req, &lut, video, dst + 1, 1, 2);
            aston_preview_rows(raw, &req, &lut, video, dst + 1, 0, 1);
            const uint8_t full[] = {77, 149, 29, 0, 85, 255, 43, 21, 255, 107, 128, 128};
            const uint8_t limited[] = {82, 144, 41, 16, 90, 240, 54, 34, 240, 110, 128, 128};
            auto expected = video ? limited : full;
            for (unsigned i = 0; i < 16; ++i) {
                unsigned tile = (i / 8) * 2 + (i % 4) / 2;
                assert(dst[1 + i] == expected[mode == 2 ? 3 - tile : tile]);
            }
            for (unsigned i = 0; i < 8; ++i)
                assert(dst[17 + i] == expected[4 + (mode == 2 ? 6 - (i & ~1u) + i % 2 : i)]);
            assert(dst[0] == 42 && dst[25] == 42);
        }
        uint8_t tone[1024];
        for (unsigned i = 0; i < 1024; ++i) tone[i] = i >> 2;
        AstonPreviewGains gains = {};
        for (uint8_t &v : raw) v = 0;
        assert(aston_preview_lut(raw, &req, tone, &gains, &lut) == 0);
        assert(gains.digital == (mode == 2 ? 3072u : 1024u));
        assert(!lut.g[64] && lut.r[1023] == 255 && lut.b[1023] == 255);
    }
}

static void testFrontExposure() {
    const unsigned kMin = 64, kMax = 2960;
    for (unsigned lines : {kMin, 1000u, kMax}) {
        for (unsigned green : {128u, 152u, 176u})
            assert(aston_front_lines(lines, green) == lines);
    }
    auto step = [](unsigned lines, unsigned green) {
        unsigned next = aston_front_lines(lines, green);
        assert(next >= kMin && next <= kMax);
        assert(next <= lines * 2u && next >= lines / 2u);
        return next;
    };
    assert(step(1000, 127) > 1000 && step(1000, 0) > 1000);
    assert(step(1000, 177) < 1000 && step(1000, 1023) < 1000);
    assert(step(kMin, 0) <= kMin * 2u && step(kMax, 0) == kMax);
    assert(step(kMax, 1023) >= kMax / 2u && step(kMin, 1023) == kMin);
    unsigned dark = kMin;
    for (int i = 0; i < 4096 && aston_front_lines(dark, 0) != dark; ++i) {
        unsigned next = step(dark, 0);
        assert(next >= dark);
        dark = next;
    }
    assert(aston_front_lines(dark, 0) == dark && dark <= kMax);
    unsigned bright = kMax;
    for (int i = 0; i < 4096 && aston_front_lines(bright, 1023) != bright; ++i) {
        unsigned next = step(bright, 1023);
        assert(next <= bright);
        bright = next;
    }
    assert(aston_front_lines(bright, 1023) == bright && bright >= kMin);
}
static void testLens() {
    HardwareCci c;
    c.io.simulateLens = true;
    c.io.mapped = 0xac15000;
    WideFocus focus;
    constexpr uint16_t chip = 0x0890;
    assert(focus.set(c,0x355,0) == -19);
    c.mode = ASTON_CAM_MODE_S5K3P9;
    assert(focus.set(c,chip,0) == -19 && c.writeLens(3,400,true) == -19);
    c.mode = ASTON_CAM_MODE_IMX890;
    assert(focus.set(c,chip,300) == -22 && !c.io.transactions);
    assert(c.writeLens(3,1024,true) == -22 && c.writeLens(4,1,false) == -22);
    assert(focus.set(c,chip,0) == 0 && focus.state.position == 403);
    assert((c.io.lensWrites == std::vector<uint32_t>{
        0x10229,0x229,0x20229,0x400629,0x80729,0x10829,0x93010339}));
    assert(focus.set(c,chip,0) == 0 && focus.state.moves == 1);
    assert(focus.set(c,chip,326) == -22 && focus.set(c,chip,767) == -22);
    assert(focus.set(c,chip,500) == -22 && focus.set(c,chip,499) == 0);
    assert(focus.set(c,chip,499) == 0 && focus.state.moves == 2);
    for (auto v : {590,660,730,766}) assert(focus.set(c,chip,v) == 0);
    focus.park(c,chip);
    assert(!focus.state.position && c.io.lensWrites.back() == 0x47010339);
    for (unsigned fail : {1,2,3}) {
        c.io.lensFault = fail;
        c.io.lensWrites.clear();
        assert(focus.set(c,chip,0) == (fail == 1 ? -84 : fail == 2 ? -6 : -5));
        assert(c.io.lensWrites.size() == (fail == 1 ? 0u : fail == 2 ? 1u : 7u));
        unsigned count = c.io.transactions;
        assert(focus.set(c,chip,0) < 0 && focus.set(c,chip,403) < 0);
        focus.park(c,chip);
        assert(c.io.transactions == count && !focus.state.error);
    }
}

static void testFocus() {
    constexpr unsigned w = 512, h = 384;
    std::vector<uint8_t> y(w*h, 100);
    assert(!aston_focus_measure(nullptr,w,h).textured);
    assert(!aston_focus_measure(y.data(),w,h).textured);
    for (unsigned i=0; i<w*h; ++i) y[i] = ((i%w + i/w*3) % 29 < 15) ? 210 : 36;
    auto sharp = aston_focus_measure(y.data(),w,h);
    assert(sharp.textured && sharp.score > 0);
    for (unsigned i=0; i<6; ++i) {
        auto copy = y;
        for (unsigned j=w; j<w*(h-1); ++j)
            y[j] = (2u*copy[j]+copy[j-w]+copy[j+w]+copy[j-1]+copy[j+1])/6;
    }
    auto soft = aston_focus_measure(y.data(),w,h);
    assert(soft.textured && soft.score < sharp.score);
    AstonAutoFocus af{};
    AstonCamFocus lens{0,327,766,403,403,1};
    AstonFocusMeasure m{};
    auto frame = [&](unsigned peak, unsigned scene) {
        unsigned d = aston_focus_diff(lens.position,peak);
        for (auto &v : m.tiles) v = scene;
        m.score = 20000000u/(2500+d*d);
        unsigned target = aston_focus_update(&af,&lens,&m);
        if (target) {
            assert(target >= 327 && target <= 766);
            assert(aston_focus_diff(target,lens.position) <= ASTON_FOCUS_MAX_STEP);
            lens.position = target;
            ++lens.moves;
        }
    };
    for (int i=0; i<90; ++i) frame(650,100);
    assert(!af.scans && lens.moves == 1);
    m.textured = 1;
    for (int i=0; i<90; ++i) frame(650,(i%2) ? 100 : 120);
    assert(!af.scans && lens.moves == 1);
    unsigned scene = 100;
    for (unsigned peak : {650,327,766,470,370,576}) {
        unsigned scans = af.scans;
        for (int i=0; i<100; ++i) frame(peak,scene);
        assert(af.scans == scans+1 && af.haveLock && af.phase == AstonFocusIdle);
        assert(aston_focus_diff(peak,lens.position) <= 17);
        unsigned moves = lens.moves;
        for (int i=0; i<300; ++i) frame(peak,scene);
        assert(lens.moves == moves && af.scans == scans+1);
        scene = 240-scene;
    }
    unsigned scans = af.scans;
    for (int i=0; i<100; ++i) frame(330,240-scene);
    assert(af.scans == scans+1 && aston_focus_diff(lens.position,330) <= 17);
    const unsigned origin = lens.position;
    for (int i=0; i<8; ++i) frame(750,35);
    assert(af.phase != AstonFocusIdle);
    for (int i=0; i<50; ++i) frame(750,(i%2) ? 50 : 180);
    assert(af.phase == AstonFocusIdle && lens.position == origin);
    lens.error = -6;
    unsigned moves = lens.moves;
    for (int i=0; i<100; ++i) frame(750,30);
    assert(lens.moves == moves);
}
int main() {
    testLens();
    testFocus();
    testColor();
    testStreamGuard();
    testFrameHistory();
    testFrontExposure();
    testPreview();
    assert(aston_camera_retry_ticks(0) == 0);
    for (unsigned n = 1; n <= 5; ++n) assert(aston_camera_retry_ticks(n) == (1u << (n - 1)));
    assert(aston_camera_retry_ticks(6) == 19 && aston_camera_retry_ticks(UINT32_MAX) == 19);
    int ends[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, ends) == 0);
    const int32_t expired = static_cast<int32_t>(ASTON_CAMERA_GRAB_TIMEOUT);
    assert(aston_camera_can_retry(ends[0],expired,0));
    for (int rc : {0,-19,-12,-28,-60}) assert(!aston_camera_can_retry(ends[0],rc,0));
    for (unsigned i=1; i<=ASTON_CAMERA_RECOVERY_INTERVAL; ++i)
        assert(!aston_camera_can_retry(ends[0],expired,i));
    assert(write(ends[1],"F",1)==1 && !aston_camera_can_retry(ends[0],expired,0));
    char cmd;
    assert(read(ends[0],&cmd,1)==1 && cmd=='F');
    assert(aston_camera_can_retry(ends[0],expired,0));
    close(ends[1]);
    assert(!aston_camera_can_retry(ends[0],expired,0));
    close(ends[0]);
    assert(!aston_camera_can_retry(-1,expired,0));
    AstonNV12Layout planes = {};
    assert(!aston_nv12_layout(0, 768, &planes));
    assert(!aston_nv12_layout(815, 612, &planes));
    assert(!aston_nv12_layout(576, 431, &planes));
    assert(!aston_nv12_layout(2050, 1536, &planes));
    assert(!aston_nv12_layout(2048, 1538, &planes));
    assert(!aston_nv12_layout(2048, 1536, nullptr));
    size_t previewW = 7, previewH = 7;
    assert(!aston_preview_size(0, &previewW, &previewH));
    assert(!aston_preview_size(ASTON_CAM_MODE_COUNT, &previewW, &previewH));
    assert(!aston_preview_size(99, &previewW, &previewH));
    assert(!aston_preview_size(1, nullptr, &previewH));
    assert(!aston_preview_size(1, &previewW, nullptr));
    for (unsigned mode = 1; mode < ASTON_CAM_MODE_COUNT; ++mode) {
        size_t w = 0, h = 0;
        assert(aston_preview_size(mode, &w, &h));
        assert((mode == 1 && w == 2048 && h == 1536) ||
               (mode == 2 && w == 1152 && h == 864) ||
               (mode == 3 && w == 1632 && h == 1224));
        assert(w <= 2048 && h <= 1536 && !(w & 1) && !(h & 1));
        assert(aston_nv12_layout(w, h, &planes));
        assert(planes.row >= w && planes.row - w < 128 && !(planes.row % 128));
        assert(!(planes.uvOffset % 16384) && !(planes.bytes % 16384));
        assert(planes.uvOffset >= planes.row * h);
        assert(planes.bytes >= planes.uvOffset + planes.row * h / 2);
        assert(planes.bytes <= 4718592);
    }
    assert(aston_nv12_layout(2048, 1536, &planes) && planes.bytes == 4718592);
    for (unsigned gpio : {104, 120, 208, 209, 112, 117}) {
        for (uint32_t original : {0x001u, 0x801u, 0x1801u}) {
            Pin pin;
            pin.io.close();
            pin.io.reg[0] = original;
            pin.io.reg[1] = 2;
            assert(pin.open(gpio));
            if (gpio == 104) pin.clockFunction();
            else if (gpio == 120 || gpio == 117) pin.output(false);
            else pin.cciFunction(true);
            const bool dual = (original & 0x800u) != 0;
            const bool front = gpio != 112 && gpio != 117;
            assert((pin.io.read(0) & 0x1000u) == ((front && dual) ? 0x1000u : original & 0x1000u));
            pin.close();
            assert(pin.io.reg[0] == original && pin.io.reg[1] == 2 && !pin.io.base);
        }
    }
    testBuffers();
    assert(!IOBufferMemoryDescriptor::live && !IOBufferMemoryDescriptor::prepared);
    HardwareCci c;
    uint32_t ver = 0;
    uint16_t chip = 0;
    c.io.reg[0] = 0x10070000;
    c.io.reg[0x11c/4] = 1;
    c.io.reg[0x118/4] = 0x90081a;
    assert(c.identify(ver, chip) == 0 && ver == 0x10070000 && chip == 0x0890);
    assert((c.io.executed == std::vector<uint32_t>{0x301a1,6,0x16002b,0x2a,7}));
    c.io.done = 0x10;
    assert(c.writeReg(0x1a,0x0100,1,1) == 0);
    assert((c.io.executed == std::vector<uint32_t>{0x301a1,6,0x01000139,7,0x108}));
    assert(c.writeReg(0x1a,0x1234,0xabcd,2) == 0);
    assert((c.io.executed == std::vector<uint32_t>{0x301a1,6,0xab341249,0xcd,7,0x108}));
    assert(c.writeReg(0x1a,0,0,3) == -22 && c.io.queue.empty());
    c.io.done = 0x08000000;
    assert(c.identify(ver,chip) == -6 && c.lastIrq == 0x08000000 && !chip);
    c.io.done = 0;
    assert(c.identify(ver,chip) == -60 && c.lastIrq == 0);
    c.io.done = 1;
    c.io.reg[0x11c/4] = 0;
    assert(c.identify(ver,chip) == -5 && c.lastIrq == 1);
    c.io.reg[0x11c/4] = 1;
    c.io.reg[0x118/4] = 0x34121a;
    assert(c.identify(ver,chip) == -8 && chip == 0x1234);
    c.io.resetAck = 0;
    assert(c.identify(ver,chip) == -110 && !chip && !c.lastIrq);
    c.io.resetAck = 1u << 24;
    c.io.done = 1u << 12;
    c.io.reg[0x21c/4] = 1;
    c.io.reg[0x218/4] = 0x093110;
    assert(c.identify(ver,chip,ASTON_CAM_MODE_S5K3P9) == 0 && chip == 0x3109);
    assert(c.io.mapped == 0xac16000 && c.io.read(0x008) == 4 && c.io.read(0x200) == 0x260038);
    assert((c.io.executed == std::vector<uint32_t>{0x30101,6,0x2b,0x2a,7}));
    c.io.done = 1u << 16;
    assert(c.writeReg(0x10,0x0100,0x0103,2)==0);
    assert((c.io.executed == std::vector<uint32_t>{0x30101,6,0x01000149,3,7,0x108}));
    c.io.done = 1u << 12;
    c.io.reg[0x218/4] = 0x55031a;
    assert(c.identify(ver,chip,ASTON_CAM_MODE_IMX355) == 0 && chip == 0x0355);
    assert(c.io.mapped == 0xac15000 && c.io.read(0x008) == 4);
    c.io.done = 1u << 29;
    assert(c.identify(ver,chip,ASTON_CAM_MODE_IMX355) == -6);
    c.io.done = 1;
    c.io.reg[0x118/4] = 0x90081a;
    assert(c.identify(ver,chip) == 0 && c.io.read(0x008) == 1);
    TestPipeline pipe;
    AstonCamStartReq layout{};
    assert(!aston_cam_layout(ASTON_CAM_MODE_COUNT,&layout));
    for (unsigned m = 0; m < ASTON_CAM_MODE_COUNT; ++m) {
        assert(aston_cam_layout(m,&layout) && cameraLayoutValid(layout));
        assert(layout.frame_bytes <= kPreviewBytes && layout.stride % 16 == 0);
        if (m < 2) continue;
        assert(layout.width == (m == 2 ? 2304u : 3264u));
        assert(layout.height == (m == 2 ? 1728u : 2448u));
        pipe.startDphy(layout.settle_cnt);
        assert(pipe.csiphy.read(0x1014)==0xd5 && pipe.csiphy.read(0x1000)==2);
        for (unsigned b : {0xe00,0,0x400,0x800,0xc00})
            assert(pipe.csiphy.read(b+8)==(m == 2 ? 28u : 32u));
        layout.settle_cnt++;
        assert(!cameraLayoutValid(layout));
    }
    pipe.startTpg13(640,480,0x2b);
    assert(pipe.tpg.read(0x7c) == 0x028001e0 && pipe.tpg.read(0x80) == 0x2b);
    assert(pipe.tpg.read(0x84) == 0x20000008 && pipe.tpg.read(0x78) == 0);
    assert(pipe.tpg.read(0x64) == 0x31);
    pipe.stopTpg13();
    assert(!pipe.tpg.read(0x64));
}
"""

with tempfile.TemporaryDirectory(prefix="aston-camera-") as td:
    exe = Path(td) / "test"
    subprocess.run([os.getenv("CXX", "clang++"), "-std=c++17", "-Wall", "-Wextra",
                    "-Werror", "-Wno-unused-const-variable", "-I", ROOT / "package", "-I", ROOT / "scripts/sideload",
                    "-x", "c++", "-", "-o", exe], input=code, text=True, check=True)
    subprocess.run([exe], check=True)
print("Aston JD5516W calibration, bounded focus, CCI0/1, IMX890/S5K3P9/IMX355, D-PHY, TPG1031, RAW10 to NV12 conversion, front exposure, preview changes, stream guards, DMA reuse, 12 buffer failures and status ABI OK")
