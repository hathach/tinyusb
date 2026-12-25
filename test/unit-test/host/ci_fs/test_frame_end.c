// SPDX-License-Identifier: MIT
#include "sie.h"

// Bus time of the longest transaction in ns, without the host's own delay (USB 2.0 5.11.3)
static double bus_time(double overhead, double bit_time, unsigned len) {
  return overhead + bit_time * (unsigned)(3.167 + 1.1667 * 8 * len);
}

// A token that starts just before the threshold ends in time, whatever was attached before
int main(void) {
  double const bit = 1000.0 / 12;
  double const eof1 = 41 * bit; // a hub may end the device's answer this early
  reset();
  for (unsigned n = 0; n < 4; n++) {
    bool const low_speed = n & 1;
    regs.CTL = low_speed ? 0 : USB_CTL_JSTATE_MASK;
    process_attach(0);
    double const reserved = regs.SOF_THLD * 8 * bit;
    assert(!!(regs.ADDR & USB_ADDR_LSEN_MASK) == low_speed);
    assert(reserved > (low_speed ? bus_time(64060, 676.67, 8) : bus_time(9107, 83.54, 64) + eof1));
    regs.ADDR = 0; // cleared by the bus reset after the detach
  }
  puts("ci_fs frame end checks passed");
  return 0;
}
