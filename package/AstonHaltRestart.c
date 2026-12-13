// SPDX-License-Identifier: MIT
// Restart and power off for the Ace 3: PSCI SYSTEM_RESET and SYSTEM_OFF through the SMC conduit (kalama's psci node, method "smc",
// the conduit ArmDTPlatform's platform-stage reset and BootReset.c use).
//
// No driver of this fileset sets PE_halt_restart, so IOPlatformExpert::haltRestart returned -1 and halt_all_cpus spun until
// PEHaltRestart's 30 s timer panicked "Halt/Restart Timed Out" (iPadOS boots 6 and later: the shutdown notifications were done in
// 826 ms, the Data volume unmounted and synchronized before them). A panic's own restart is left as it was: the panic path calls
// PE_halt_restart with kPEPanicBegin first, and a restart after that returns -1, so the panic screen stays up.
#include <machine/machine_routines.h>
#include <stdint.h>
#include <string.h>
#include <pexpert/pexpert.h>
#include "BootResetCore.h"

extern vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, uint32_t flags);

enum {
  AstonSpmiCore = 0xc400000,
  AstonSpmiCoreSize = 0x3000,
  AstonSpmiObsrvr = 0xc440000,
  AstonSpmiChnls = 0xc500000,
  AstonSpmiCnfg = 0xc42d000,
  AstonSpmiCnfgSize = 0x4000
};

extern int (*PE_halt_restart)(unsigned int type);

// IOKit/IOPlatformExpert.h
enum {
  kHaltCPU = 0, kRestartCPU = 1, kPanicRestartCPU = 4, kPanicBegin = 7, kPanicEnd = 8, kPanicRestartCPUNoCallouts = 9,
  kPanicDiagnosticsDone = 10, kPanicDiagnosticsInProgress = 11
};
enum {PsciSystemOff = 0x84000008u, PsciSystemReset = 0x84000009u};

static volatile int panicking;

static void psci(uint64_t fid) {
  register uint64_t x0 __asm__("x0") = fid, x1 __asm__("x1") = 0, x2 __asm__("x2") = 0, x3 __asm__("x3") = 0;
  __asm__ volatile("smc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3) :: "memory", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13",
                   "x14", "x15", "x16", "x17");
}

static int aston_halt_restart(unsigned int type) {
  switch (type) {
  case kPanicBegin: case kPanicEnd: case kPanicRestartCPU: case kPanicRestartCPUNoCallouts: case kPanicDiagnosticsDone:
  case kPanicDiagnosticsInProgress:
    panicking = 1;
    return -1;
  case kRestartCPU: case kHaltCPU:
    if (panicking) return -1;
    __asm__ volatile("dsb sy" ::: "memory");
    psci(type == kHaltCPU ? PsciSystemOff : PsciSystemReset);
    return -1;   // PSCI returned: the caller spins and the timer panics, as without this hook
  default:
    return -1;
  }
}

// From the board probes (LegacyDisplayProbe.cpp). aston-halt-restart=0 leaves PE_halt_restart unset. Another driver's hook is kept.
void aston_halt_restart_install(void) {
  uint32_t on = 1;
  PE_parse_boot_argn("aston-halt-restart", &on, sizeof on);
  if (on && !PE_halt_restart) PE_halt_restart = aston_halt_restart;
}

static volatile uint32_t *aston_map_io(uint64_t phys, uint64_t size) {
  return (volatile uint32_t *)ml_io_map_unmappable((vm_offset_t)phys, (vm_size_t)size, 7);
}

// Read, arm ("bootloader" = 2 in bits 7:1), or clear PMK8550 SDAM 0x071:0x48 over SPMI arbiter v7.
// action: 0 = probe (read-only), 1 = arm bootloader, 2 = clear bits 7:1.
// Returns 0 on success or a negative error code; packs diagnostics into *out_info when non-NULL.
int aston_reboot_reason_ctl(uint32_t action, uint64_t *out_info) {
  struct br_arbiter a = {NULL, NULL, 0};
  struct br_found f = {0, 0, -1, -1};
  volatile uint32_t *obs = NULL, *chn = NULL;
  uint64_t obs_size = 0, chn_size = 0;
  uint8_t before = 0xff, after = 0xff;
  int rc = 0;

  if (action > 2u) {
    rc = -22;
    goto out;
  }

  a.core = aston_map_io(AstonSpmiCore, AstonSpmiCoreSize);
  a.cnfg = aston_map_io(AstonSpmiCnfg, AstonSpmiCnfgSize);
  if (!a.core || !a.cnfg) {
    rc = -12;
    goto out;
  }

  if (br_find(&a, &f) != 0) {
    rc = -2;
    goto out;
  }

  obs_size = ((uint64_t)BR_OBS_APID_STRIDE * ((uint64_t)f.apid + 1) + 0xfff) & ~0xfffull;
  obs = aston_map_io(AstonSpmiObsrvr, obs_size);
  if (!obs) {
    rc = -12;
    goto out;
  }

  if (action == 0u) {
    int rr = br_read8(obs, &a, f.apid, BR_REBOOT_CELL, &before);
    after = before;
    rc = rr ? -(10 + rr) : 0;
    goto out;
  }

  if (f.owner != a.ee) {
    rc = -13;
    goto out;
  }

  chn_size = (uint64_t)BR_CHNL_APID_STRIDE * ((uint64_t)f.apid + 1);
  chn = aston_map_io(AstonSpmiChnls, chn_size);
  if (!chn) {
    rc = -12;
    goto out;
  }

  {
    const uint8_t reason = action == 1u ? BR_REBOOT_BOOTLOADER : 0u;
    int wr = br_set_reboot_reason(obs, chn, &a, f.apid, reason, &before, &after);
    rc = wr ? -(100 + wr) : 0;
  }

out:
  if (out_info) {
    const uint16_t apid_u16 = f.apid >= 0 ? (uint16_t)f.apid : 0xffffu;
    const uint8_t owner_u8 = f.owner >= 0 ? (uint8_t)f.owner : 0xffu;
    const uint8_t writable = (f.apid >= 0 && f.owner == a.ee) ? 1u : 0u;
    *out_info = ((uint64_t)before) |
                ((uint64_t)after << 8) |
                ((uint64_t)apid_u16 << 16) |
                ((uint64_t)owner_u8 << 32) |
                ((uint64_t)writable << 40);
  }
  if (chn) ml_io_unmap((vm_offset_t)chn, (vm_size_t)chn_size);
  if (obs) ml_io_unmap((vm_offset_t)obs, (vm_size_t)obs_size);
  if (a.cnfg) ml_io_unmap((vm_offset_t)a.cnfg, AstonSpmiCnfgSize);
  if (a.core) ml_io_unmap((vm_offset_t)a.core, AstonSpmiCoreSize);
  return rc;
}
