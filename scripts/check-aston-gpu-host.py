#!/usr/bin/env python3
"""Exercise the board governor and the pinned display driver's actual refresh methods."""
from pathlib import Path
import os
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
GOP = Path(sys.argv[1]) if len(sys.argv) > 1 else ROOT.parent / 'UniXNU/drivers/GopFramebuffer'
PATCH = ROOT / 'unixnu-patches/GopFramebuffer/0001-report-fixed-60hz.patch'
POLICY = r'''
#include <cassert>
#include <cstring>
#include "AstonGpuPolicy.h"

void testPolicy() {
    volatile uint32_t stats[20][4] = {};
    assert(!aston_gpu_submits(nullptr));
    for (auto &row : stats) row[0] = 1;
    assert(aston_gpu_submits(stats) == 2);
    stats[5][0] = 0;
    stats[19][0] = UINT32_MAX;
    AstonFrameWindow w;
    w.previous = aston_gpu_submits(stats);
    ++stats[19][0];
    assert(!w.sample(aston_gpu_submits(stats)));
    ++stats[6][0];
    assert(!w.sample(aston_gpu_submits(stats)));
    ++stats[5][0];
    assert(w.sample(aston_gpu_submits(stats)));
    assert(w.sample(aston_gpu_submits(stats)));
    assert(!w.sample(aston_gpu_submits(stats)));
    for (unsigned pattern = 0; pattern < 256; ++pattern) {
        AstonFrameWindow b;
        uint32_t count = 0;
        for (unsigned i = 0; i < 8; ++i) {
            count += (pattern >> i) & 1;
            const unsigned recent = (pattern & ((2u << i)-1u)) >> (i < 3 ? 0 : i-3);
            assert(b.sample(count) == (__builtin_popcount(recent) >= 2));
        }
    }
    AstonScrollBoost b;
    const uint64_t span = 2400, gap = 80;
    assert(!b.sample(1, 1, false, span, gap));
    assert(!b.sample(17, 2, false, span, gap));
    assert(b.sample(33, 3, true, span, gap));
    assert(b.sample(112, 3, false, span, gap));
    assert(!b.sample(113, 3, false, span, gap));
    assert(!b.sample(129, 3, false, span, gap));
    assert(!b.sample(145, 4, false, span, gap));
    for (uint64_t t = 161; t < 2433; t += 16)
        assert(b.sample(t, (uint32_t)t, false, span, gap));
    assert(!b.sample(2433, 2433, false, span, gap));
    assert(!b.sample(2449, 2449, true, 0, gap));
    assert(b.sample(2465, 2465, true, span, gap));
    assert(b.sample(4800, 4800, true, span, gap));
    assert(b.sample(4900, 4900, false, span, gap));
    assert(!b.sample(7200, 7200, false, span, gap));
    assert(aston_frame_bucket(16667) == 0 && aston_frame_bucket(24999) == 0);
    assert(aston_frame_bucket(25000) == 1 && aston_frame_bucket(41999) == 1);
    assert(aston_frame_bucket(42000) == 2 && aston_frame_bucket(100000) == 2);
    assert(aston_frame_bucket(100001) == 3);
}

using IOOptionBits = unsigned;
static bool published, registered, observed, baseOK = true;
static unsigned rate, lockMode;
void PE_parse_boot_argn(const char *key, unsigned *out, unsigned) {
    *out = !strcmp(key, "vsync-fixed") ? lockMode : 1;
}
void native_legacy_backend_guard(int, void *, void *) { assert(false); }
unsigned native_legacy_refresh_hz() { return rate; }
void native_legacy_set_refresh_properties(void *) { assert(!registered); published = true; }
void native_legacy_registration_observed(void *) { assert(registered); observed = true; }
void nanoseconds_to_absolutetime(uint64_t n, uint64_t *out) { *out = n; }
void native_legacy_vsync_observed(unsigned event, unsigned hz) { assert(event==5 && hz==rate); }
struct IOService {
    virtual void registerService(IOOptionBits) { registered = true; }
};
struct IOMobileFramebufferLegacy : IOService {
    virtual bool getRefreshAttributes(uint64_t *w, bool) {
        if (w) for (unsigned i=0; i<6; ++i) w[i] = i+1;
        return baseOK;
    }
};
struct Display : IOMobileFramebufferLegacy {
    bool primary = true;
'''
MAIN = r'''
};
int main() {
    testPolicy();
    Display d;
    for (rate = 0; rate <= 241; ++rate) {
        for (lockMode = 0; lockMode <= 2; ++lockMode) {
            const bool change = (rate > 60 && rate <= 240) || (rate == 60 && lockMode == 1);
            for (unsigned primary = 0; primary <= 1; ++primary) {
                published = registered = observed = false;
                d.primary = primary;
                d.registerService();
                assert(registered && observed && published == (primary && change));
            }
            for (unsigned fixed = 0; fixed <= 1; ++fixed) {
                uint64_t w[6];
                assert(d.getRefreshAttributes(w, fixed));
                uint64_t interval = change ? (1ull << 32) / rate : 1;
                uint64_t ticks = change ? (interval * 1000000000ull >> 32) : 2;
                bool equal = change && (fixed || lockMode == 1);
                assert(w[0] == interval && w[1] == ticks);
                assert(w[2] == (equal ? interval : 3) && w[3] == (equal ? ticks : 4));
                assert(w[4] == 5 && w[5] == 6);
            }
        }
    }
    assert(!d.getRefreshAttributes(nullptr, false));
    baseOK = false;
    uint64_t w[6];
    assert(!d.getRefreshAttributes(w, true));
}
'''

with tempfile.TemporaryDirectory() as t:
    path = Path(t)
    for name in ('NativeLegacyDisplay.cpp', 'README.md'):
        shutil.copyfile(GOP / name, path / name)
    apply = ['git', 'apply']
    if subprocess.run([*apply, '--reverse', '--check', PATCH], cwd=t, capture_output=True).returncode:
        subprocess.run([*apply, PATCH], cwd=t, check=True)
    src = (path / 'NativeLegacyDisplay.cpp').read_text()
    def method(signature):
        start = src.index(signature)
        return src[start:src.index('\n    }', start) + 6] + '\n'
    unit = path / 'test.cpp'
    unit.write_text(POLICY + method('    void registerService(IOOptionBits options=0) override {')
                    + method('    bool getRefreshAttributes(uint64_t *words,bool fixed) override {') + MAIN)
    exe = path / 'gpu-test'
    subprocess.run([os.getenv('CXX', 'clang++'), '-std=c++17', '-Wall', '-Wextra', '-Werror',
                    '-O1', '-fsanitize=address,undefined', '-I', ROOT / 'package', unit, '-o', exe], check=True)
    subprocess.run([exe], check=True)
    print('Aston GPU host checks passed (submits, scroll, transfer intervals, refresh modes)')
