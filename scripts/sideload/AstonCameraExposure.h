// SPDX-License-Identifier: MIT
#pragma once

// PJE110 S5K3P9 preview mode 1 uses 3008 lines per frame. Leave at
// least 48 lines for sensor readout. Never change frame length or PLL.
enum { AstonFrontInitial = 256, AstonFrontMin = 64, AstonFrontMax = 2960 };
static inline unsigned aston_front_lines(unsigned current, unsigned green) {
    if (current < AstonFrontMin) current = AstonFrontMin;
    if (current > AstonFrontMax) current = AstonFrontMax;
    if (green >= 128 && green <= 176) return current;
    unsigned next = current * 150u / (green ? green : 1u);
    if (next > current * 2u) next = current * 2u;
    if (next < (current + 1u) / 2u) next = (current + 1u) / 2u;
    if (next < AstonFrontMin) next = AstonFrontMin;
    if (next > AstonFrontMax) next = AstonFrontMax;
    return next;
}
