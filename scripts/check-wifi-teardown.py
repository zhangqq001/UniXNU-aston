#!/usr/bin/env python3
"""Run the pinned station mailbox and dispatch code against a synchronous event sink."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
module = root / 'drivers/Ath12kWifi'
src = (module / 'src/nw_mainline.c').read_text()


def section(start, end):
    return src[src.index(start):src.index(end, src.index(start))]


prefix = r'''
#include "nw_abi.h"
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
typedef uint8_t u8;
typedef uint32_t u32;
typedef uint64_t u64;
#ifndef ERFKILL
#define ERFKILL 132
#endif
#define ETH_ALEN 6
#define ether_addr_equal(a,b) (!memcmp((a),(b),6))
#define memzero_explicit(p,n) memset((p),0,(n))
#define lx_shared_spin_lock(p) assert(!locked++)
#define lx_shared_spin_unlock(p) assert(locked-- == 1)
#define lx_now_ms() now
#define note_wake() ((void)0)
#define lx_log(...) ((void)0)
#define nw_mainline_poll() ((void)0)
#define nw_control_put(...) 0
#define nw_control_put_u32(...) 0
#define put_unaligned_le32(a,b) (*(b) = (u8)(a))
#define nw_cfg80211_begin_attempt() attempt_error
#define nw_cfg80211_set_power(on) ((void)(on), 0)
enum { NW_CONTROL_JOIN_REQUEST=1, NW_CONTROL_DISCONNECT_REQUEST,
       NW_CONTROL_SCAN_REQUEST, NW_CONTROL_POWER_REQUEST };
struct nw_control_builder { unsigned operation; };
static int nw_cfg80211_event_begin(struct nw_control_builder *b, u8 *bytes, size_t n, unsigned op, int flags) {
  assert(bytes && n && !flags); b->operation = op; return 0;
}
static int send_error, attempt_error, locked, leaves;
static bool replace_with_power;
static u64 now;
static struct nw_wifi_status status;
static struct nw_bss_info *bsses;
static struct nw_wifi_events nw_events;
struct nw_wifi_stats nw_wifi_stats;
static unsigned epoch, bss_count;
static int join(void) { return nw_wifi_connect((const u8 *)"lab", 3, NULL, NULL, 0); }
static int nw_cfg80211_event_send(struct nw_control_builder *b) {
  assert(!locked);
  if (b->operation == NW_CONTROL_DISCONNECT_REQUEST) {
    ++leaves;
    assert(nw_wifi_teardown_pending() && join() == -EBUSY);
    if (replace_with_power) nw_wifi_power(1);
  }
  return send_error;
}
'''
body = (section('struct ui_request {', 'struct tx_packet {') +
        section('static bool stopping;', 'static struct work_struct') +
        section('static void clear_connection(', 'static void event(') +
        section('static bool teardown_pending_locked(', 'int nw_wifi_bss_count(') +
        section('void nw_mainline_run(void)', 'void nw_mainline_poll(void)'))
main = r'''
int main(void) {
  radio.enabled = true;
  assert(!nw_wifi_teardown_pending() && !join());
  nw_wifi_disconnect();
  assert(status.state == NW_STA_IDLE && nw_wifi_teardown_pending() && join() == -EBUSY);
  send_error = -EAGAIN; nw_mainline_run();
  assert(leaves == 1 && !teardown_active && nw_wifi_teardown_pending());
  send_error = 0; nw_mainline_run();
  assert(leaves == 2 && !nw_wifi_teardown_pending() && !join());
  nw_wifi_disconnect(); attempt_error = -ENOTCONN; nw_mainline_run();
  assert(!nw_wifi_teardown_pending() && !join());
  nw_wifi_disconnect(); attempt_error = 0; send_error = -ERFKILL; nw_mainline_run();
  assert(!nw_wifi_teardown_pending() && !join());
  nw_wifi_disconnect(); send_error = 0; replace_with_power = true; nw_mainline_run();
  assert(!teardown_active && nw_wifi_teardown_pending() && join() == -EBUSY);
  nw_mainline_run(); assert(!nw_wifi_teardown_pending() && !join());
  nw_wifi_power(0); assert(join() == -ENETDOWN);
  nw_mainline_run(); assert(!nw_wifi_teardown_pending() && join() == -ENETDOWN);
  nw_wifi_power(1); assert(join() == -EBUSY); nw_mainline_run(); assert(!join());
  replace_with_power = false; now = 30001; nw_mainline_run();
  assert(status.result == NW_RES_TIMEOUT && !nw_wifi_teardown_pending() && !locked);
  puts("PASS: driver mailbox, idle-before-dispatch race, busy, retry, terminal replies, power and timeout");
}
'''
with tempfile.TemporaryDirectory() as d:
    target = Path(d) / 'station'
    subprocess.run(['clang', '-x', 'c', '-std=c11', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-I', str(module/'include'),
                    '-', '-o', target], input=prefix+body+main, text=True, check=True)
    subprocess.run([target], check=True)
