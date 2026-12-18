#!/usr/bin/env python3
"""Exercise the board's real packet observer and bounded receive-stall policy."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / 'package/WifiNet.cpp').read_text()
observer = source[source.index('struct Kinds {'):source.index('// Receive measurements')]
unit = r'''
#include "AstonWifiHealth.h"
#include <cassert>
#include <cstdio>
#include <cstring>
using H = AstonWifiHealth;
static H gHealth{};
static uint8_t gMac[6] = {2,3,4,5,6,7};
static void log(int, const char *, ...) {}
''' + observer + r'''
int main() {
  uint8_t e[300]{};
  e[12] = 8; e[14] = 0x45; e[23] = 17; e[16] = 1; e[17] = 30;
  e[38] = 1; e[39] = 10;
  uint8_t *b = e + 42;
  b[1] = 1; b[2] = 6;
  memcpy(b + 28, gMac, 6);
  const uint8_t opts[] = {99,130,83,99,0,53,1,1,3,4,1,2,3,4,6,4,2,3,4,5,255};
  memcpy(b+236, opts, sizeof opts);
  auto frame = [&](bool out, uint8_t msg) {
    e[35] = out ? 68 : 67; e[37] = out ? 67 : 68;
    b[0] = out ? 1 : 2; b[243] = msg;
    note_frame(e, sizeof e, out);
  };
  gHealth.link(true);
  assert(gHealth.protect(14999) && !gHealth.protect(15000));
  frame(true,1); frame(false,2); frame(true,3);
  assert(gHealth.get(H::Discover)==1 && gHealth.get(H::Offer)==1 && gHealth.get(H::Request)==1);
  assert(gHealth.protect(15000) && gHealth.protect(29999) && !gHealth.protect(30000));
  b[28] ^= 1; frame(false,5); b[28] ^= 1;
  assert(!gHealth.get(H::Ack) && gHealth.get(H::Waiting));
  for (size_t n = 0; n < sizeof(e); ++n) note_frame(e,n,false);
  b[245]=255; frame(false,5); b[245]=4;
  assert(!gHealth.get(H::Ack));
  frame(false,5); assert(gHealth.get(H::Ack)==1 && gHealth.get(H::Options)==3 && !gHealth.protect(15000));
  frame(false,6); assert(gHealth.get(H::Nak)==1 && !gHealth.get(H::Options) && gHealth.get(H::Waiting));
  b[250]=15; frame(false,5); assert(gHealth.get(H::Options)==1);
  e[20]=32; frame(true,3); e[20]=0;
  e[14]=0x41; frame(true,3); e[14]=0x45;
  assert(gHealth.get(H::Request)==1);
  e[37]=53; note_frame(e,64,true); e[35]=53; e[37]=80; note_frame(e,64,false);
  assert(gHealth.get(H::DnsIn)==1 && gHealth.get(H::DnsOut)==1);
  gHealth.link(false); assert(!gHealth.get(H::Waiting) && !gHealth.get(H::Options));
  AstonWifiInputWatch w{};
  assert(!w.sample(0,0) && !w.sample(0,0) && w.stalled == 0);
  assert(!w.sample(0,1) && w.sample(0,1) && w.sample(0,1));
  for (int i=0; i<200; ++i) assert(!w.sample(0,1));
  assert(!w.sample(1,1) && w.stalled==0);
  assert(!w.sample(1,2) && !w.sample(2,2) && w.stalled==0);
  puts("PASS: DHCP, malformed/foreign frames, DNS, channel hold, silent single-packet stall and kick limit");
}
'''
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp)/'health'
    subprocess.run(['clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror', '-O1',
                    '-fsanitize=address,undefined', '-I', root/'package', '-x', 'c++', '-', '-o', exe],
                   input=unit, text=True, check=True)
    subprocess.run([exe], check=True)
