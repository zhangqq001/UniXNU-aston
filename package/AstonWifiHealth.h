// SPDX-License-Identifier: BSD-2-Clause-Patent
// Link diagnostics for iOS. Only counters and flags cross the registry boundary.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "WifiScanPolicy.h"

struct AstonWifiHealth {
  enum Index { Up, Lost, Timeout, Discover, Offer, Request, Ack, Nak, Options, DnsOut, DnsIn, Waiting, Count };
  uint32_t values[Count];
  void note(Index i) { __atomic_fetch_add(&values[i], 1u, __ATOMIC_RELAXED); }
  uint32_t get(Index i) const { return __atomic_load_n(&values[i], __ATOMIC_RELAXED); }
  void set(Index i, uint32_t v) { __atomic_store_n(&values[i], v, __ATOMIC_RELAXED); }
  void link(bool up) {
    set(Waiting, 0); set(Options, 0);
    if (up) note(Up);
  }
  // Keep the new link on channel while waiting for a lease. A broken server
  // must not make the list of other networks inaccessible indefinitely.
  bool protect(uint64_t age_ms) const {
    return age_ms < SHENG_WIFI_LINK_SETTLE_MS || (age_ms < 30000 && get(Waiting));
  }
  // Inspect only bounded DHCP options. Ignore broadcasts intended for another
  // client. No client or router address, transaction ID or domain is retained.
  unsigned dhcp(const uint8_t *b, size_t n, bool out, const uint8_t *local) {
    if (n < 240 || b[0] != (out ? 1 : 2) || b[1] != 1 || b[2] != 6 ||
        b[236] != 99 || b[237] != 130 || b[238] != 83 || b[239] != 99) return 0;
    for (unsigned i = 0; i != 6; ++i) if (b[28+i] != local[i]) return 0;
    unsigned msg = 0, options = 0;
    for (size_t p = 240; p < n;) {
      const unsigned code = b[p++];
      if (!code) continue;
      if (code == 255) break;
      if (p == n) return 0;
      const unsigned len = b[p++];
      if (len > n - p) return 0;
      if (code == 53 && len == 1) msg = b[p];
      if (len >= 4 && !(len & 3)) {
        if (code == 3) options |= 1;
        if (code == 6) options |= 2;
      }
      p += len;
    }
    if (out && (msg == 1 || msg == 3)) {
      note(msg == 1 ? Discover : Request);
      set(Waiting, 1);
    } else if (!out && msg == 2) note(Offer);
    else if (!out && (msg == 5 || msg == 6)) {
      note(msg == 5 ? Ack : Nak);
      set(Options, msg == 5 ? options : 0);
      set(Waiting, msg == 6);
    }
    return msg;
  }
};

// New frames may stop after one DHCP reply. Check that backlog on the next
// quiet tick too. Limit recovery to two kicks per stall, reset on progress.
struct AstonWifiInputWatch {
  uint64_t in;
  uint32_t frames;
  unsigned stalled;
  bool sample(uint64_t consumed, uint32_t submitted) {
    const bool progress = consumed != in, offered = submitted != frames;
    in = consumed; frames = submitted;
    if (progress) stalled = 0;
    else if ((offered || stalled) && stalled < 4) ++stalled;
    return stalled == 2 || stalled == 3;
  }
};
