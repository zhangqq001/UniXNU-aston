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
static_assert(sizeof(AstonCamStatus) == 80, "status ABI");
static void IODelay(unsigned) {}
""" + section("constexpr uint64_t kTlmm", "struct Mmio {") + r"""
struct Mmio {
    bool base = true;
    uint32_t reg[1024] = {};
    uint32_t done = 1, resetAck = 1u << 24;
    std::vector<uint32_t> queue, executed;
    bool open(uint64_t address, uint32_t len) {
        assert(address == 0xac15000 && len == 4096);
        return base;
    }
    uint32_t read(unsigned off) {
        if (off == 0x304) return queue.size();
        return reg[off/4];
    }
    void write(unsigned off, uint32_t value) {
        reg[off/4] = value;
        switch (off) {
        case 0x004: reg[0xc0c/4] = resetAck; break;
        case 0x034: reg[0xc0c/4] = 1u << 25; break;
        case 0x310: queue.push_back(value); break;
        case 0xc08: reg[0xc0c/4] &= ~value; break;
        case 0x008:
            assert(value == 1 && reg[0x300/4] == queue.size());
            executed = queue;
            queue.clear();
            reg[0xc0c/4] = done;
            break;
        }
    }
};
""" + section("struct HardwareCci {", "struct CamssPipeline {") + r"""
struct TestPipeline {
    Mmio tpg;
""" + section("    void startTpg13(", "    void startCsiphy2Cphy(") + r"""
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
int main() {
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
    TestPipeline pipe;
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
                    "-Werror", "-Wno-unused-const-variable", "-I", ROOT / "package",
                    "-x", "c++", "-", "-o", exe], input=code, text=True, check=True)
    subprocess.run([exe], check=True)
print("Aston CCI, TPG1031, RAW10 layouts, DMA reuse, 12 buffer failures and status ABI OK")
